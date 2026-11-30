#include "desklens_vcam.h"
#include "desklens_vcam_shm.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

// {D35C1E45-7A2B-4F11-9C08-4445534B4C45}
static const GUID CLSID_DeskLensVirtualCameraSource =
    {0xd35c1e45, 0x7a2b, 0x4f11, {0x9c, 0x08, 0x44, 0x45, 0x53, 0x4b, 0x4c, 0x45}};

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    T* Get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }
    T** operator&() { Reset(); return &ptr_; }
    void Reset() { if (ptr_) { ptr_->Release(); ptr_ = nullptr; } }
private:
    T* ptr_{nullptr};
};

// Minimal COM interface declarations for Windows 11 IMFVirtualCamera (mfsensorgroup.dll on Win11 Build 22000+)
struct __declspec(uuid("193A0C2D-2E8C-45B2-A730-31D8A99D99B1")) IUnknownVirtualCam;
enum DeskLensMfVcamType { MF_VCAM_TYPE_SOFTWARE = 0 };
enum DeskLensMfVcamLifetime { MF_VCAM_LIFETIME_SESSION = 0 };
enum DeskLensMfVcamAccess { MF_VCAM_ACCESS_CURRENT_USER = 0 };

struct DeskLensIMFVirtualCamera : public IMFAttributes {
    virtual HRESULT STDMETHODCALLTYPE AddDeviceSourceInfo(LPCWSTR DeviceSourceInfo) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddProperty(const void* pKey, ULONG Type, const BYTE* pbData, ULONG cbData) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddRegistryEntry(LPCWSTR EntryName, LPCWSTR SubkeyPath, DWORD dwRegType, const BYTE* pbData, ULONG cbData) = 0;
    virtual HRESULT STDMETHODCALLTYPE Start(IMFAsyncCallback* pCallback) = 0;
    virtual HRESULT STDMETHODCALLTYPE Stop() = 0;
    virtual HRESULT STDMETHODCALLTYPE Remove() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMediaSource(IMFMediaSource** ppMediaSource) = 0;
    virtual HRESULT STDMETHODCALLTYPE SendCameraProperty(REFGUID propertySet, ULONG propertyId, ULONG propertyFlags, void* propertyPayload, ULONG propertyPayloadLength, void* data, ULONG dataLength, ULONG* dataWritten) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateSyncEvent(REFGUID kseventSet, ULONG kseventId, ULONG kseventFlags, HANDLE eventHandle, void** cameraSyncEvent) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateSyncSemaphore(REFGUID kseventSet, ULONG kseventId, ULONG kseventFlags, HANDLE semaphoreHandle, LONG semaphoreCount, void** cameraSyncSemaphore) = 0;
    virtual HRESULT STDMETHODCALLTYPE Shutdown() = 0;
};

typedef HRESULT(WINAPI* PFN_MFCreateVirtualCamera)(
    DeskLensMfVcamType type,
    DeskLensMfVcamLifetime lifetime,
    DeskLensMfVcamAccess access,
    LPCWSTR friendlyName,
    LPCWSTR sourceId,
    const GUID* categories,
    ULONG categoryCount,
    DeskLensIMFVirtualCamera** virtualCamera);

PFN_MFCreateVirtualCamera LoadMFCreateVirtualCamera(HMODULE* outMod = nullptr) {
    HMODULE mod = ::LoadLibraryW(L"mfsensorgroup.dll");
    if (!mod) return nullptr;
    auto fn = reinterpret_cast<PFN_MFCreateVirtualCamera>(::GetProcAddress(mod, "MFCreateVirtualCamera"));
    if (outMod) *outMod = mod;
    return fn;
}

bool IsComSourceRegistered() {
    HKEY hKey = nullptr;
    const wchar_t* subkey = L"SOFTWARE\\Classes\\CLSID\\" DESKLENS_VCAM_CLSID_STR L"\\InprocServer32";
    if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        ::RegCloseKey(hKey);
        return true;
    }
    return false;
}

uint64_t NowMicros() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    return static_cast<uint64_t>((now.QuadPart * 1000000ULL) / freq.QuadPart);
}

void WideToUtf8(const wchar_t* src, char* dst, size_t dstLen) {
    if (!dst || dstLen == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    int n = ::WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, static_cast<int>(dstLen), nullptr, nullptr);
    if (n <= 0) dst[0] = '\0';
}

bool FindH264Decoder(ComPtr<IMFTransform>& outMft, std::string& outName) {
    MFT_REGISTER_TYPE_INFO inType{MFMediaType_Video, MFVideoFormat_H264};
    UINT32 flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = ::MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &inType, nullptr, &activates, &count);
    if (FAILED(hr) || count == 0) {
        if (activates) ::CoTaskMemFree(activates);
        return false;
    }
    bool ok = false;
    for (UINT32 i = 0; i < count; ++i) {
        if (!ok) {
            ComPtr<IMFTransform> cand;
            if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&cand)))) {
                wchar_t* nameW = nullptr;
                UINT32 nameLen = 0;
                char buf[128] = "MF H.264 Decoder";
                if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nameW, &nameLen))) {
                    WideToUtf8(nameW, buf, sizeof(buf));
                    ::CoTaskMemFree(nameW);
                }
                outMft.Reset();
                cand->QueryInterface(IID_PPV_ARGS(&outMft));
                outName = buf;
                ok = true;
            }
        }
        activates[i]->Release();
    }
    ::CoTaskMemFree(activates);
    return ok;
}

} // namespace

struct DeskLensVcamSession {
    uint32_t width{1280};
    uint32_t height{720};
    uint32_t out_stride{1280};
    uint32_t fps{30};
    HANDLE shm_file{nullptr};
    HANDLE shm_handle{nullptr};
    DeskLensVcamShmHeader* shm_ptr{nullptr};
    DeskLensIMFVirtualCamera* vcam{nullptr};
    HRESULT last_hr{S_OK};
    ComPtr<IMFTransform> decoder;
    DWORD in_stream_id{0};
    DWORD out_stream_id{0};
    bool output_provides_samples{false};
    uint32_t in_buf_size{0};
    uint32_t out_buf_size{0};
    uint64_t frame_seq{0};
    ComPtr<IMFSample> reusable_in_sample;
    ComPtr<IMFMediaBuffer> reusable_in_buf;
    ComPtr<IMFSample> reusable_out_sample;
    ComPtr<IMFMediaBuffer> reusable_out_buf;

    bool EnsureInputSample(uint32_t minBytes) {
        if (!reusable_in_sample || !reusable_in_buf || in_buf_size < minBytes) {
            in_buf_size = (std::max)(minBytes, 65536u);
            reusable_in_sample.Reset();
            reusable_in_buf.Reset();
            if (FAILED(::MFCreateSample(&reusable_in_sample)) ||
                FAILED(::MFCreateMemoryBuffer(in_buf_size, &reusable_in_buf)) ||
                !reusable_in_sample || !reusable_in_buf) {
                return false;
            }
            reusable_in_sample->AddBuffer(reusable_in_buf.Get());
        }
        return true;
    }

    void EnsureOutputSample(uint32_t minBytes) {
        if (!reusable_out_sample || !reusable_out_buf || out_buf_size < minBytes) {
            out_buf_size = (std::max)(out_buf_size, minBytes);
            reusable_out_sample.Reset();
            reusable_out_buf.Reset();
            ::MFCreateSample(&reusable_out_sample);
            ::MFCreateMemoryBuffer(out_buf_size, &reusable_out_buf);
            if (reusable_out_sample && reusable_out_buf) {
                reusable_out_sample->AddBuffer(reusable_out_buf.Get());
            }
        }
        if (reusable_out_buf) {
            reusable_out_buf->SetCurrentLength(0);
        }
    }

    void RefreshOutputGeometry() {
        out_stride = width;
        if (!decoder) return;
        ComPtr<IMFMediaType> cur;
        if (SUCCEEDED(decoder->GetOutputCurrentType(out_stream_id, &cur)) && cur) {
            UINT32 w = 0, h = 0, s = 0;
            MFVideoArea area{};
            UINT32 areaSize = 0;
            if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &areaSize)) &&
                areaSize == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
                width = static_cast<uint32_t>(area.Area.cx);
                height = static_cast<uint32_t>(area.Area.cy);
                out_stride = width;
            } else if (SUCCEEDED(::MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
                width = w;
                height = h;
                out_stride = w;
            }
            if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))) {
                int32_t signedS = static_cast<int32_t>(s);
                uint32_t absS = static_cast<uint32_t>(signedS < 0 ? -signedS : signedS);
                if (absS >= width) out_stride = absS;
            }
        }
    }

    bool InitShm() {
        wchar_t dirPath[MAX_PATH]{};
        wchar_t filePath[MAX_PATH]{};
        DeskLensGetVcamShmPaths(dirPath, MAX_PATH, filePath, MAX_PATH);
        ::CreateDirectoryW(dirPath, nullptr);

        shm_file = ::CreateFileW(
            filePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (shm_file == INVALID_HANDLE_VALUE) {
            shm_file = nullptr;
            return false;
        }

        LARGE_INTEGER reqSize{};
        reqSize.QuadPart = static_cast<LONGLONG>(DESKLENS_VCAM_SHM_TOTAL_BYTES);
        LARGE_INTEGER curSize{};
        if (!::GetFileSizeEx(shm_file, &curSize) || curSize.QuadPart < reqSize.QuadPart) {
            ::SetFilePointerEx(shm_file, reqSize, nullptr, FILE_BEGIN);
            ::SetEndOfFile(shm_file);
        }

        shm_handle = ::CreateFileMappingW(
            shm_file,
            nullptr,
            PAGE_READWRITE,
            static_cast<DWORD>(reqSize.QuadPart >> 32),
            static_cast<DWORD>(reqSize.QuadPart & 0xFFFFFFFFULL),
            nullptr);
        if (!shm_handle) {
            ::CloseHandle(shm_file);
            shm_file = nullptr;
            return false;
        }
        shm_ptr = static_cast<DeskLensVcamShmHeader*>(
            ::MapViewOfFile(shm_handle, FILE_MAP_ALL_ACCESS, 0, 0, DESKLENS_VCAM_SHM_TOTAL_BYTES));
        if (!shm_ptr) {
            ::CloseHandle(shm_handle);
            ::CloseHandle(shm_file);
            shm_handle = nullptr;
            shm_file = nullptr;
            return false;
        }
        std::memset(shm_ptr, 0, sizeof(DeskLensVcamShmHeader));
        shm_ptr->magic = DESKLENS_VCAM_MAGIC;
        shm_ptr->version = 1;
        shm_ptr->width = width;
        shm_ptr->height = height;
        shm_ptr->stride = width;
        return true;
    }

    bool InitDecoder() {
        ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);

        std::string decName;
        if (!FindH264Decoder(decoder, decName)) return false;

        ComPtr<IMFAttributes> decAttrs;
        if (SUCCEEDED(decoder->GetAttributes(&decAttrs)) && decAttrs) {
            decAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        ComPtr<ICodecAPI> codecApi;
        if (SUCCEEDED(decoder->QueryInterface(IID_PPV_ARGS(&codecApi))) && codecApi) {
            VARIANT v{};
            VariantInit(&v);
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            codecApi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        }

        DWORD inCount = 0, outCount = 0;
        if (SUCCEEDED(decoder->GetStreamCount(&inCount, &outCount)) && inCount > 0 && outCount > 0) {
            std::vector<DWORD> inIds(inCount), outIds(outCount);
            if (SUCCEEDED(decoder->GetStreamIDs(inCount, inIds.data(), outCount, outIds.data()))) {
                in_stream_id = inIds[0];
                out_stream_id = outIds[0];
            }
        }

        ComPtr<IMFMediaType> inType;
        ::MFCreateMediaType(&inType);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        ::MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width, height);
        ::MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fps, 1);
        if (FAILED(decoder->SetInputType(in_stream_id, inType.Get(), 0))) return false;

        ComPtr<IMFMediaType> outType;
        for (DWORD idx = 0; SUCCEEDED(decoder->GetOutputAvailableType(out_stream_id, idx, &outType)); ++idx) {
            GUID sub{};
            if (SUCCEEDED(outType->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_NV12) {
                if (SUCCEEDED(decoder->SetOutputType(out_stream_id, outType.Get(), 0))) {
                    break;
                }
            }
            outType.Reset();
        }
        if (!outType) {
            ::MFCreateMediaType(&outType);
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            ::MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, width, height);
            if (FAILED(decoder->SetOutputType(out_stream_id, outType.Get(), 0))) return false;
        }
        RefreshOutputGeometry();

        MFT_OUTPUT_STREAM_INFO osi{};
        if (SUCCEEDED(decoder->GetOutputStreamInfo(out_stream_id, &osi))) {
            output_provides_samples = (osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
            uint32_t frameBytes = (out_stride * height * 3) / 2;
            out_buf_size = (std::max)(frameBytes, static_cast<uint32_t>(osi.cbSize));
        } else {
            out_buf_size = (out_stride * height * 3) / 2;
        }
        decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    ~DeskLensVcamSession() {
        if (vcam) {
            vcam->Stop();
            vcam->Remove();
            vcam->Shutdown();
            vcam->Release();
            vcam = nullptr;
        }
        if (shm_ptr) {
            shm_ptr->active = 0;
            ::UnmapViewOfFile(shm_ptr);
        }
        if (shm_handle) ::CloseHandle(shm_handle);
        if (shm_file) ::CloseHandle(shm_file);
    }
};

extern "C" {

DESKLENS_VCAM_API int32_t desklens_vcam_probe(DeskLensVcamCaps* out_caps) {
    if (!out_caps) return -1;
    std::memset(out_caps, 0, sizeof(*out_caps));
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);

    HMODULE mod = nullptr;
    auto fn = LoadMFCreateVirtualCamera(&mod);
    out_caps->mf_api_available = (fn != nullptr) ? 1 : 0;
    out_caps->com_source_registered = IsComSourceRegistered() ? 1 : 0;

    ComPtr<IMFTransform> dec;
    std::string decName;
    if (FindH264Decoder(dec, decName)) {
        out_caps->h264_decoder_available = 1;
        std::snprintf(out_caps->decoder_name, sizeof(out_caps->decoder_name), "%s", decName.c_str());
    }

    if (out_caps->mf_api_available && out_caps->com_source_registered) {
        std::snprintf(out_caps->note, sizeof(out_caps->note),
            "Windows 11 Virtual Camera ready (DeskLens Camera COM source registered).");
    } else if (out_caps->mf_api_available) {
        std::snprintf(out_caps->note, sizeof(out_caps->note),
            "Windows 11 MFCreateVirtualCamera API available. Register driver to expose DeskLens Camera.");
    } else {
        std::snprintf(out_caps->note, sizeof(out_caps->note),
            "MFCreateVirtualCamera requires Windows 11 Build 22000 or newer.");
    }
    return 0;
}

DESKLENS_VCAM_API DeskLensVcamSession* desklens_vcam_create(uint32_t width, uint32_t height, uint32_t fps) {
    auto* s = new DeskLensVcamSession();
    s->width = (std::min)(width ? width : 1280u, DESKLENS_VCAM_MAX_WIDTH);
    s->height = (std::min)(height ? height : 720u, DESKLENS_VCAM_MAX_HEIGHT);
    s->fps = fps ? fps : 30;
    if (!s->InitShm()) {
        delete s;
        return nullptr;
    }
    s->InitDecoder();
    return s;
}

DESKLENS_VCAM_API int32_t desklens_vcam_start(DeskLensVcamSession* session, uint32_t* out_os_camera_active) {
    if (!session) return -1;
    if (out_os_camera_active) *out_os_camera_active = 0;
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);

    if (session->vcam) {
        if (out_os_camera_active) *out_os_camera_active = 1;
        return 0;
    }

    auto fn = LoadMFCreateVirtualCamera();
    if (!fn) {
        session->last_hr = E_NOTIMPL;
        return 0;
    }
    if (!IsComSourceRegistered()) {
        session->last_hr = REGDB_E_CLASSNOTREG;
        return 0;
    }

    HRESULT hr = fn(
        MF_VCAM_TYPE_SOFTWARE,
        MF_VCAM_LIFETIME_SESSION,
        MF_VCAM_ACCESS_CURRENT_USER,
        L"DeskLens Camera",
        DESKLENS_VCAM_CLSID_STR,
        nullptr,
        0,
        &session->vcam);
    session->last_hr = hr;
    if (SUCCEEDED(hr) && session->vcam) {
        hr = session->vcam->Start(nullptr);
        session->last_hr = hr;
        if (SUCCEEDED(hr)) {
            if (out_os_camera_active) *out_os_camera_active = 1;
        }
    }
    return 0;
}

DESKLENS_VCAM_API int32_t desklens_vcam_last_hr(DeskLensVcamSession* session) {
    return session ? static_cast<int32_t>(session->last_hr) : E_POINTER;
}

static inline void PublishShmHeader(
    DeskLensVcamSession* session,
    uint32_t width,
    uint32_t height,
    uint32_t nv12_size,
    uint64_t timestamp_us) {
    session->shm_ptr->width = width;
    session->shm_ptr->height = height;
    session->shm_ptr->stride = width;
    session->shm_ptr->nv12_size = nv12_size;
    session->shm_ptr->timestamp_us = timestamp_us;
    session->shm_ptr->active = 1;
    std::atomic_thread_fence(std::memory_order_release);
    session->shm_ptr->frame_seq = ++session->frame_seq;
}

DESKLENS_VCAM_API int32_t desklens_vcam_push_nv12(
    DeskLensVcamSession* session,
    const uint8_t* nv12_data,
    uint32_t nv12_size,
    uint32_t width,
    uint32_t height,
    uint64_t timestamp_us) {
    if (!session || !session->shm_ptr || !nv12_data) return -1;
    if (nv12_size > DESKLENS_VCAM_MAX_NV12_BYTES) return -2;

    uint8_t* dst = reinterpret_cast<uint8_t*>(session->shm_ptr) + sizeof(DeskLensVcamShmHeader);
    std::memcpy(dst, nv12_data, nv12_size);
    PublishShmHeader(session, width, height, nv12_size, timestamp_us);
    return 1;
}

DESKLENS_VCAM_API void desklens_vcam_set_standby(DeskLensVcamSession* session) {
    if (session && session->shm_ptr) {
        session->shm_ptr->active = 0;
    }
}

static void TransformNv12Direct(
    const uint8_t* src,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStride,
    uint32_t rotDeg,
    bool mirrorX,
    uint8_t* dst,
    uint32_t& outW,
    uint32_t& outH
) {
    rotDeg = rotDeg % 360;
    outW = (rotDeg == 90 || rotDeg == 270) ? srcH : srcW;
    outH = (rotDeg == 90 || rotDeg == 270) ? srcW : srcH;

    const uint8_t* srcY = src;
    const uint8_t* srcUV = src + static_cast<size_t>(srcStride) * srcH;
    uint8_t* dstY = dst;
    uint8_t* dstUV = dstY + static_cast<size_t>(outW) * outH;
    const uint32_t sCw = srcW / 2;
    const uint32_t sCh = srcH / 2;

    if (rotDeg == 0) {
        // Mirror X only (rotDeg == 0 && !mirrorX is handled by memcpy)
        for (uint32_t dy = 0; dy < srcH; ++dy) {
            const uint8_t* sRow = srcY + static_cast<size_t>(dy) * srcStride;
            uint8_t* dRow = dstY + static_cast<size_t>(dy) * outW;
            for (uint32_t dx = 0; dx < outW; ++dx) {
                dRow[dx] = sRow[srcW - 1 - dx];
            }
        }
        for (uint32_t dy = 0; dy < sCh; ++dy) {
            const uint8_t* sRow = srcUV + static_cast<size_t>(dy) * srcStride;
            uint8_t* dRow = dstUV + static_cast<size_t>(dy) * outW;
            for (uint32_t dx = 0; dx < sCw; ++dx) {
                const size_t sIdx = static_cast<size_t>(sCw - 1 - dx) * 2;
                dRow[dx * 2] = sRow[sIdx];
                dRow[dx * 2 + 1] = sRow[sIdx + 1];
            }
        }
        return;
    }

    if (rotDeg == 180) {
        for (uint32_t dy = 0; dy < outH; ++dy) {
            const uint8_t* sRow = srcY + static_cast<size_t>(srcH - 1 - dy) * srcStride;
            uint8_t* dRow = dstY + static_cast<size_t>(dy) * outW;
            if (mirrorX) {
                std::memcpy(dRow, sRow, outW);
            } else {
                for (uint32_t dx = 0; dx < outW; ++dx) {
                    dRow[dx] = sRow[srcW - 1 - dx];
                }
            }
        }
        for (uint32_t dy = 0; dy < sCh; ++dy) {
            const uint8_t* sRow = srcUV + static_cast<size_t>(sCh - 1 - dy) * srcStride;
            uint8_t* dRow = dstUV + static_cast<size_t>(dy) * outW;
            if (mirrorX) {
                std::memcpy(dRow, sRow, outW);
            } else {
                for (uint32_t dx = 0; dx < sCw; ++dx) {
                    const size_t sIdx = static_cast<size_t>(sCw - 1 - dx) * 2;
                    dRow[dx * 2] = sRow[sIdx];
                    dRow[dx * 2 + 1] = sRow[sIdx + 1];
                }
            }
        }
        return;
    }

    // 16x16 cache-tiled transpose for 90 and 270 deg
    constexpr uint32_t TILE = 16;
    if (rotDeg == 90) {
        for (uint32_t ty = 0; ty < outH; ty += TILE) {
            const uint32_t yEnd = (std::min)(ty + TILE, outH);
            for (uint32_t tx = 0; tx < outW; tx += TILE) {
                const uint32_t xEnd = (std::min)(tx + TILE, outW);
                for (uint32_t dy = ty; dy < yEnd; ++dy) {
                    uint8_t* dRow = dstY + static_cast<size_t>(dy) * outW;
                    for (uint32_t dx = tx; dx < xEnd; ++dx) {
                        const uint32_t effDx = mirrorX ? (outW - 1 - dx) : dx;
                        dRow[dx] = srcY[static_cast<size_t>(srcH - 1 - effDx) * srcStride + dy];
                    }
                }
            }
        }
        const uint32_t dCh = outH / 2;
        const uint32_t dCw = outW / 2;
        for (uint32_t ty = 0; ty < dCh; ty += TILE) {
            const uint32_t yEnd = (std::min)(ty + TILE, dCh);
            for (uint32_t tx = 0; tx < dCw; tx += TILE) {
                const uint32_t xEnd = (std::min)(tx + TILE, dCw);
                for (uint32_t dy = ty; dy < yEnd; ++dy) {
                    uint8_t* dRow = dstUV + static_cast<size_t>(dy) * outW;
                    for (uint32_t dx = tx; dx < xEnd; ++dx) {
                        const uint32_t effDx = mirrorX ? (dCw - 1 - dx) : dx;
                        const size_t sIdx = static_cast<size_t>(sCh - 1 - effDx) * srcStride + static_cast<size_t>(dy) * 2;
                        dRow[dx * 2] = srcUV[sIdx];
                        dRow[dx * 2 + 1] = srcUV[sIdx + 1];
                    }
                }
            }
        }
    } else { // 270
        for (uint32_t ty = 0; ty < outH; ty += TILE) {
            const uint32_t yEnd = (std::min)(ty + TILE, outH);
            for (uint32_t tx = 0; tx < outW; tx += TILE) {
                const uint32_t xEnd = (std::min)(tx + TILE, outW);
                for (uint32_t dy = ty; dy < yEnd; ++dy) {
                    const uint32_t sx = srcW - 1 - dy;
                    uint8_t* dRow = dstY + static_cast<size_t>(dy) * outW;
                    for (uint32_t dx = tx; dx < xEnd; ++dx) {
                        const uint32_t effDx = mirrorX ? (outW - 1 - dx) : dx;
                        dRow[dx] = srcY[static_cast<size_t>(effDx) * srcStride + sx];
                    }
                }
            }
        }
        const uint32_t dCh = outH / 2;
        const uint32_t dCw = outW / 2;
        for (uint32_t ty = 0; ty < dCh; ty += TILE) {
            const uint32_t yEnd = (std::min)(ty + TILE, dCh);
            for (uint32_t tx = 0; tx < dCw; tx += TILE) {
                const uint32_t xEnd = (std::min)(tx + TILE, dCw);
                for (uint32_t dy = ty; dy < yEnd; ++dy) {
                    const uint32_t sx = sCw - 1 - dy;
                    uint8_t* dRow = dstUV + static_cast<size_t>(dy) * outW;
                    for (uint32_t dx = tx; dx < xEnd; ++dx) {
                        const uint32_t effDx = mirrorX ? (dCw - 1 - dx) : dx;
                        const size_t sIdx = static_cast<size_t>(effDx) * srcStride + static_cast<size_t>(sx) * 2;
                        dRow[dx * 2] = srcUV[sIdx];
                        dRow[dx * 2 + 1] = srcUV[sIdx + 1];
                    }
                }
            }
        }
    }
}

DESKLENS_VCAM_API int32_t desklens_vcam_push_h264_ex(
    DeskLensVcamSession* session,
    const uint8_t* nal_data,
    uint32_t nal_size,
    uint64_t timestamp_us,
    uint32_t rotation_deg,
    uint32_t mirror_x,
    uint64_t* out_decode_us) {
    if (!session || !nal_data || nal_size == 0) return -1;
    if (!session->decoder) return -2;

    const uint64_t t0 = NowMicros();
    if (!session->EnsureInputSample(nal_size)) return -3;
    BYTE* ptr = nullptr;
    if (FAILED(session->reusable_in_buf->Lock(&ptr, nullptr, nullptr))) return -3;
    std::memcpy(ptr, nal_data, nal_size);
    session->reusable_in_buf->Unlock();
    session->reusable_in_buf->SetCurrentLength(nal_size);
    session->reusable_in_sample->SetSampleTime(static_cast<LONGLONG>(timestamp_us * 10ULL));

    HRESULT hr = session->decoder->ProcessInput(session->in_stream_id, session->reusable_in_sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        MFT_OUTPUT_DATA_BUFFER drainData{};
        drainData.dwStreamID = session->out_stream_id;
        if (!session->output_provides_samples) {
            session->EnsureOutputSample(session->out_buf_size);
            drainData.pSample = session->reusable_out_sample.Get();
        }
        DWORD drainStatus = 0;
        if (SUCCEEDED(session->decoder->ProcessOutput(0, 1, &drainData, &drainStatus))) {
            if (session->output_provides_samples && drainData.pSample) drainData.pSample->Release();
        }
        if (drainData.pEvents) drainData.pEvents->Release();
        hr = session->decoder->ProcessInput(session->in_stream_id, session->reusable_in_sample.Get(), 0);
    }
    if (FAILED(hr)) {
        // Recover cleanly when stream geometry/SPS changes (e.g. 720p -> 480p)
        session->decoder->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        session->decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        hr = session->decoder->ProcessInput(session->in_stream_id, session->reusable_in_sample.Get(), 0);
    }
    if (FAILED(hr)) return -4;

    int32_t published = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        MFT_OUTPUT_DATA_BUFFER outData{};
        outData.dwStreamID = session->out_stream_id;
        if (!session->output_provides_samples) {
            session->EnsureOutputSample(session->out_buf_size);
            outData.pSample = session->reusable_out_sample.Get();
        }
        DWORD status = 0;
        hr = session->decoder->ProcessOutput(0, 1, &outData, &status);
        if (outData.pEvents) outData.pEvents->Release();
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> newType;
            for (DWORD idx = 0; SUCCEEDED(session->decoder->GetOutputAvailableType(session->out_stream_id, idx, &newType)); ++idx) {
                GUID sub{};
                if (SUCCEEDED(newType->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_NV12) {
                    if (SUCCEEDED(session->decoder->SetOutputType(session->out_stream_id, newType.Get(), 0))) {
                        session->RefreshOutputGeometry();
                    }
                    break;
                }
                newType.Reset();
            }
            continue;
        }
        if (SUCCEEDED(hr) && outData.pSample) {
            ComPtr<IMFMediaBuffer> contig;
            if (SUCCEEDED(outData.pSample->ConvertToContiguousBuffer(&contig))) {
                BYTE* nv12 = nullptr;
                DWORD nv12Len = 0;
                if (SUCCEEDED(contig->Lock(&nv12, nullptr, &nv12Len)) && nv12Len > 0) {
                    const uint32_t w = session->width;
                    const uint32_t h = session->height;
                    const uint32_t stride = session->out_stride > w ? session->out_stride : w;
                    const uint32_t minNeeded = (stride * h * 3) / 2;
                    if (session->shm_ptr && (nv12Len >= minNeeded || (stride == w && nv12Len >= (w * h * 3) / 2))) {
                        const uint32_t rot = rotation_deg % 360;
                        const bool mir = (mirror_x != 0);
                        uint8_t* shmDst = reinterpret_cast<uint8_t*>(session->shm_ptr) + sizeof(DeskLensVcamShmHeader);
                        const uint32_t expected = (w * h * 3) / 2;
                        if (expected <= DESKLENS_VCAM_MAX_NV12_BYTES) {
                            if (rot == 0 && !mir && stride == w) {
                                std::memcpy(shmDst, nv12, expected);
                                PublishShmHeader(session, w, h, expected, timestamp_us);
                                published = 1;
                            } else if (rot == 0 && !mir) {
                                const uint8_t* srcY = nv12;
                                const uint8_t* srcUV = nv12 + static_cast<size_t>(stride) * h;
                                uint8_t* dstY = shmDst;
                                uint8_t* dstUV = dstY + static_cast<size_t>(w) * h;
                                for (uint32_t y = 0; y < h; ++y) {
                                    std::memcpy(dstY + static_cast<size_t>(y) * w, srcY + static_cast<size_t>(y) * stride, w);
                                }
                                for (uint32_t y = 0; y < h / 2; ++y) {
                                    std::memcpy(dstUV + static_cast<size_t>(y) * w, srcUV + static_cast<size_t>(y) * stride, w);
                                }
                                PublishShmHeader(session, w, h, expected, timestamp_us);
                                published = 1;
                            } else {
                                uint32_t outW = w;
                                uint32_t outH = h;
                                TransformNv12Direct(nv12, w, h, stride, rot, mir, shmDst, outW, outH);
                                PublishShmHeader(session, outW, outH, (outW * outH * 3) / 2, timestamp_us);
                                published = 1;
                            }
                        }
                    }
                    contig->Unlock();
                }
            }
            if (session->output_provides_samples && outData.pSample) {
                outData.pSample->Release();
            }
        }
    }

    const uint64_t t1 = NowMicros();
    if (out_decode_us) *out_decode_us = t1 - t0;
    return published;
}

DESKLENS_VCAM_API int32_t desklens_vcam_push_h264(
    DeskLensVcamSession* session,
    const uint8_t* nal_data,
    uint32_t nal_size,
    uint64_t timestamp_us,
    uint64_t* out_decode_us) {
    return desklens_vcam_push_h264_ex(session, nal_data, nal_size, timestamp_us, 0, 0, out_decode_us);
}

DESKLENS_VCAM_API void desklens_vcam_stop(DeskLensVcamSession* session) {
    if (!session) return;
    if (session->vcam) {
        session->vcam->Stop();
        session->vcam->Remove();
        session->vcam->Shutdown();
        session->vcam->Release();
        session->vcam = nullptr;
    }
    if (session->shm_ptr) session->shm_ptr->active = 0;
}

DESKLENS_VCAM_API void desklens_vcam_destroy(DeskLensVcamSession* session) {
    delete session;
}

} // extern "C"
