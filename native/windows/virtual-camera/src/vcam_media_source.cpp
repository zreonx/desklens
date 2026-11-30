#include "desklens_vcam_shm.h"
#include <windows.h>
#include <timeapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <ks.h>
#include <ksproxy.h>
#include <shlwapi.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

// In-process COM Custom Media Source + IMFActivate for Windows 11 FrameServer (MFCreateVirtualCamera).
// Reads NV12 video frames published to %ProgramData%\DeskLens\vcam_frame.bin by desklens_vcam.dll.

namespace {

// {D35C1E45-7A2B-4F11-9C08-4445534B4C45}
static const GUID CLSID_DeskLensVirtualCameraSource =
    {0xd35c1e45, 0x7a2b, 0x4f11, {0x9c, 0x08, 0x44, 0x45, 0x53, 0x4b, 0x4c, 0x45}};

// PINNAME_VIDEO_CAPTURE {FB6C4281-0353-11D1-905F-0000C0CC16BA}
static const GUID DESKLENS_PINNAME_VIDEO_CAPTURE =
    {0xfb6c4281, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}};

// IID_IKsControl {28F54685-06FD-11D2-B27A-00A0C9223196}
static const GUID DESKLENS_IID_IKsControl =
    {0x28f54685, 0x06fd, 0x11d2, {0xb2, 0x7a, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96}};

HRESULT CreateVideoMediaType(UINT32 width, UINT32 height, UINT32 fps, IMFMediaType** outMt) {
    if (!outMt) return E_POINTER;
    *outMt = nullptr;
    IMFMediaType* mt = nullptr;
    HRESULT hr = ::MFCreateMediaType(&mt);
    if (FAILED(hr)) return hr;

    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    ::MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, width, height);
    ::MFSetAttributeRatio(mt, MF_MT_FRAME_RATE, fps, 1);
    ::MFSetAttributeRatio(mt, MF_MT_FRAME_RATE_RANGE_MIN, fps, 1);
    ::MFSetAttributeRatio(mt, MF_MT_FRAME_RATE_RANGE_MAX, fps, 1);
    ::MFSetAttributeRatio(mt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    mt->SetUINT32(MF_MT_DEFAULT_STRIDE, width);
    mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    mt->SetUINT32(MF_MT_SAMPLE_SIZE, (width * height * 3) / 2);
    *outMt = mt;
    return S_OK;
}

} // namespace

static HMODULE g_module = nullptr;
static std::atomic<long> g_refCount{0};

class DeskLensCamStream;

class DeskLensCamSource final : public IMFMediaSourceEx, public IMFGetService, public IKsControl {
public:
    DeskLensCamSource();
    ~DeskLensCamSource();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_ref;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent) override {
        return m_eventQueue ? m_eventQueue->GetEvent(dwFlags, ppEvent) : MF_E_SHUTDOWN;
    }
    HRESULT STDMETHODCALLTYPE BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState) override {
        return m_eventQueue ? m_eventQueue->BeginGetEvent(pCallback, punkState) : MF_E_SHUTDOWN;
    }
    HRESULT STDMETHODCALLTYPE EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) override {
        return m_eventQueue ? m_eventQueue->EndGetEvent(pResult, ppEvent) : MF_E_SHUTDOWN;
    }
    HRESULT STDMETHODCALLTYPE QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus, const PROPVARIANT* pvValue) override {
        return m_eventQueue ? m_eventQueue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue) : MF_E_SHUTDOWN;
    }

    HRESULT STDMETHODCALLTYPE GetCharacteristics(DWORD* pdwCharacteristics) override {
        if (!pdwCharacteristics) return E_POINTER;
        *pdwCharacteristics = MFMEDIASOURCE_IS_LIVE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreatePresentationDescriptor(IMFPresentationDescriptor** ppPD) override;
    HRESULT STDMETHODCALLTYPE Start(IMFPresentationDescriptor* pPD, const GUID* pguidTimeFormat, const PROPVARIANT* pvarStartPos) override;
    HRESULT STDMETHODCALLTYPE Stop() override;
    HRESULT STDMETHODCALLTYPE Pause() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Shutdown() override;

    HRESULT STDMETHODCALLTYPE GetSourceAttributes(IMFAttributes** ppAttributes) override;
    HRESULT STDMETHODCALLTYPE GetStreamAttributes(DWORD dwStreamIdentifier, IMFAttributes** ppAttributes) override;
    HRESULT STDMETHODCALLTYPE SetD3DManager(IUnknown* pManager) override;

    HRESULT STDMETHODCALLTYPE GetService(REFGUID guidService, REFIID riid, LPVOID* ppvObject) override;

    STDMETHODIMP_(NTSTATUS) KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP_(NTSTATUS) KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP_(NTSTATUS) KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

private:
    std::atomic<ULONG> m_ref{1};
    CRITICAL_SECTION m_cs{};
    IMFMediaEventQueue* m_eventQueue{nullptr};
    IMFAttributes* m_sourceAttrs{nullptr};
    IMFAttributes* m_streamAttrs{nullptr};
    IMFPresentationDescriptor* m_pd{nullptr};
    DeskLensCamStream* m_stream{nullptr};
    IUnknown* m_d3dManager{nullptr};
    bool m_startedOnce{false};
    bool m_shutdown{false};
};

class DeskLensCamStream final : public IMFMediaStream2, public IKsControl {
public:
    ~DeskLensCamStream() {
        CloseShm();
        if (m_eventQueue) m_eventQueue->Release();
        if (m_sd) m_sd->Release();
        if (m_parent) m_parent->Release();
        ::DeleteCriticalSection(&m_cs);
    }

    DeskLensCamStream(DeskLensCamSource* parent, IMFStreamDescriptor* sd)
        : m_parent(parent), m_sd(sd) {
        m_parent->AddRef();
        m_sd->AddRef();
        ::InitializeCriticalSection(&m_cs);
        ::MFCreateEventQueue(&m_eventQueue);
        ::QueryPerformanceFrequency(&m_qpcFreq);
        TryOpenShm();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (::IsEqualIID(riid, DESKLENS_IID_IKsControl)) {
            *ppv = static_cast<IKsControl*>(this);
            AddRef();
            return S_OK;
        }
        static const QITAB qit[] = {
            QITABENT(DeskLensCamStream, IMFMediaStream2),
            QITABENT(DeskLensCamStream, IMFMediaStream),
            QITABENT(DeskLensCamStream, IMFMediaEventGenerator),
            {0}
        };
        return ::QISearch(this, qit, riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_ref;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE GetEvent(DWORD f, IMFMediaEvent** e) override {
        return m_eventQueue ? m_eventQueue->GetEvent(f, e) : MF_E_SHUTDOWN;
    }
    HRESULT STDMETHODCALLTYPE BeginGetEvent(IMFAsyncCallback* cb, IUnknown* st) override {
        return m_eventQueue ? m_eventQueue->BeginGetEvent(cb, st) : MF_E_SHUTDOWN;
    }
    HRESULT STDMETHODCALLTYPE EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override {
        return m_eventQueue ? m_eventQueue->EndGetEvent(r, e) : MF_E_SHUTDOWN;
    }
    HRESULT STDMETHODCALLTYPE QueueEvent(MediaEventType met, REFGUID ext, HRESULT hr, const PROPVARIANT* pv) override {
        return m_eventQueue ? m_eventQueue->QueueEventParamVar(met, ext, hr, pv) : MF_E_SHUTDOWN;
    }

    HRESULT STDMETHODCALLTYPE GetMediaSource(IMFMediaSource** ppMediaSource) override {
        if (!ppMediaSource) return E_POINTER;
        *ppMediaSource = m_parent;
        m_parent->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamDescriptor(IMFStreamDescriptor** ppStreamDescriptor) override {
        if (!ppStreamDescriptor) return E_POINTER;
        *ppStreamDescriptor = m_sd;
        m_sd->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE RequestSample(IUnknown* pToken) override {
        ::EnterCriticalSection(&m_cs);
        if (m_shutdown) {
            ::LeaveCriticalSection(&m_cs);
            return MF_E_SHUTDOWN;
        }
        if (!m_shmPtr) {
            TryOpenShm();
        }

        PaceFrame();

        const uint32_t outW = m_outWidth;
        const uint32_t outH = m_outHeight;
        const DWORD sz = (outW * outH * 3) / 2;

        IMFMediaBuffer* buf = nullptr;
        HRESULT hr = ::MFCreateMemoryBuffer(sz, &buf);
        if (SUCCEEDED(hr)) {
            BYTE* dst = nullptr;
            if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr))) {
                if (m_shmPtr && m_shmPtr->magic == DESKLENS_VCAM_MAGIC && m_shmPtr->active && m_shmPtr->width > 0 && m_shmPtr->height > 0) {
                    m_lastDeliveredSeq = m_shmPtr->frame_seq;
                    const uint32_t srcW = m_shmPtr->width;
                    const uint32_t srcH = m_shmPtr->height;
                    const uint32_t srcStride = m_shmPtr->stride ? m_shmPtr->stride : srcW;
                    const uint32_t needed = (srcStride * srcH * 3) / 2;
                    if (m_shmPtr->nv12_size >= needed) {
                        const uint8_t* src = reinterpret_cast<const uint8_t*>(m_shmPtr) + sizeof(DeskLensVcamShmHeader);
                        if (srcW == outW && srcH == outH && srcStride == outW) {
                            std::memcpy(dst, src, sz);
                        } else {
                            FitNv12Cached(src, srcW, srcH, srcStride, dst, outW, outH);
                        }
                    } else {
                        FillStandbyNv12(dst, outW, outH);
                    }
                } else {
                    FillStandbyNv12(dst, outW, outH);
                }
                buf->Unlock();
                buf->SetCurrentLength(sz);
            }
            IMFSample* sample = nullptr;
            if (SUCCEEDED(::MFCreateSample(&sample))) {
                sample->AddBuffer(buf);
                LONGLONG nowHns = ::MFGetSystemTime();
                sample->SetSampleTime(nowHns);
                sample->SetSampleDuration(10000000LL / (m_outFps ? m_outFps : 30));
                sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
                if (pToken) sample->SetUnknown(MFSampleExtension_Token, pToken);
                m_eventQueue->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample);
                sample->Release();
            }
            buf->Release();
        }
        ::LeaveCriticalSection(&m_cs);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE SetStreamState(MF_STREAM_STATE value) override {
        ::EnterCriticalSection(&m_cs);
        m_streamState = value;
        ::LeaveCriticalSection(&m_cs);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamState(MF_STREAM_STATE* value) override {
        if (!value) return E_POINTER;
        ::EnterCriticalSection(&m_cs);
        *value = m_streamState;
        ::LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    STDMETHODIMP_(NTSTATUS) KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP_(NTSTATUS) KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP_(NTSTATUS) KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG* BytesReturned) override {
        if (BytesReturned) *BytesReturned = 0;
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    void SetOutputFormat(UINT32 width, UINT32 height, UINT32 fps) {
        ::EnterCriticalSection(&m_cs);
        m_outWidth = width ? width : 1280;
        m_outHeight = height ? height : 720;
        m_outFps = fps ? fps : 30;
        ::LeaveCriticalSection(&m_cs);
    }

    void NotifyStarted(const PROPVARIANT* pvarStartPos) {
        ::EnterCriticalSection(&m_cs);
        m_streamState = MF_STREAM_STATE_RUNNING;
        ::LeaveCriticalSection(&m_cs);
        if (m_eventQueue) {
            m_eventQueue->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, pvarStartPos);
        }
    }
    void NotifyStopped() {
        ::EnterCriticalSection(&m_cs);
        m_streamState = MF_STREAM_STATE_STOPPED;
        ::LeaveCriticalSection(&m_cs);
        if (m_eventQueue) {
            m_eventQueue->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
        }
    }
    void ShutdownStream() {
        ::EnterCriticalSection(&m_cs);
        m_shutdown = true;
        m_streamState = MF_STREAM_STATE_STOPPED;
        if (m_eventQueue) m_eventQueue->Shutdown();
        ::LeaveCriticalSection(&m_cs);
    }

private:
    void TryOpenShm() {
        wchar_t filePath[MAX_PATH]{};
        DeskLensGetVcamShmPaths(nullptr, 0, filePath, MAX_PATH);
        m_file = ::CreateFileW(
            filePath,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (m_file == INVALID_HANDLE_VALUE) {
            m_file = nullptr;
            return;
        }
        m_shm = ::CreateFileMappingW(m_file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!m_shm) {
            ::CloseHandle(m_file);
            m_file = nullptr;
            return;
        }
        m_shmPtr = static_cast<const DeskLensVcamShmHeader*>(
            ::MapViewOfFile(m_shm, FILE_MAP_READ, 0, 0, DESKLENS_VCAM_SHM_TOTAL_BYTES));
        if (!m_shmPtr) {
            CloseShm();
        }
    }

    void CloseShm() {
        if (m_shmPtr) {
            ::UnmapViewOfFile(m_shmPtr);
            m_shmPtr = nullptr;
        }
        if (m_shm) {
            ::CloseHandle(m_shm);
            m_shm = nullptr;
        }
        if (m_file) {
            ::CloseHandle(m_file);
            m_file = nullptr;
        }
    }

    void FitNv12Cached(
        const uint8_t* src,
        uint32_t srcW,
        uint32_t srcH,
        uint32_t srcStride,
        uint8_t* dst,
        uint32_t dstW,
        uint32_t dstH
    ) {
        if (srcW == 0 || srcH == 0 || dstW == 0 || dstH == 0) {
            FillStandbyNv12(dst, dstW, dstH);
            return;
        }
        if (srcW != m_cachedSrcW || srcH != m_cachedSrcH || dstW != m_cachedDstW || dstH != m_cachedDstH) {
            m_cachedSrcW = srcW;
            m_cachedSrcH = srcH;
            m_cachedDstW = dstW;
            m_cachedDstH = dstH;

            uint32_t fitW = dstW;
            uint32_t fitH = (dstW * srcH) / srcW;
            if (fitH > dstH) {
                fitH = dstH;
                fitW = (dstH * srcW) / srcH;
            }
            fitW &= ~1u;
            fitH &= ~1u;
            m_cachedFitW = fitW;
            m_cachedFitH = fitH;
            m_cachedOffX = (fitW <= dstW) ? (((dstW - fitW) / 2) & ~1u) : 0;
            m_cachedOffY = (fitH <= dstH) ? (((dstH - fitH) / 2) & ~1u) : 0;

            m_xMapY.resize(fitW);
            for (uint32_t x = 0; x < fitW; ++x) {
                m_xMapY[x] = (x * srcW) / fitW;
            }
            const uint32_t fitCw = fitW / 2;
            const uint32_t srcCw = srcW / 2;
            m_xMapUV.resize(fitCw);
            for (uint32_t x = 0; x < fitCw; ++x) {
                m_xMapUV[x] = ((x * srcCw) / fitCw) * 2;
            }
        }

        const uint32_t fitW = m_cachedFitW;
        const uint32_t fitH = m_cachedFitH;
        const uint32_t offX = m_cachedOffX;
        const uint32_t offY = m_cachedOffY;

        if (fitW < 2 || fitH < 2) {
            std::memset(dst, 16, static_cast<size_t>(dstW) * dstH);
            std::memset(dst + static_cast<size_t>(dstW) * dstH, 128, (static_cast<size_t>(dstW) * dstH) / 2);
            return;
        }

        // Only fill letterbox bars when there is actual padding
        if (offX != 0 || offY != 0) {
            std::memset(dst, 16, static_cast<size_t>(dstW) * dstH);
            std::memset(dst + static_cast<size_t>(dstW) * dstH, 128, (static_cast<size_t>(dstW) * dstH) / 2);
        }

        const uint8_t* srcY = src;
        const uint8_t* srcUV = src + static_cast<size_t>(srcStride) * srcH;
        uint8_t* dstY = dst;
        uint8_t* dstUV = dst + static_cast<size_t>(dstW) * dstH;
        const uint32_t* xMapY = m_xMapY.data();

        for (uint32_t y = 0; y < fitH; ++y) {
            const uint32_t sy = (y * srcH) / fitH;
            const uint8_t* sRow = srcY + static_cast<size_t>(sy) * srcStride;
            uint8_t* dRow = dstY + static_cast<size_t>(offY + y) * dstW + offX;
            for (uint32_t x = 0; x < fitW; ++x) {
                dRow[x] = sRow[xMapY[x]];
            }
        }

        const uint32_t srcCh = srcH / 2;
        const uint32_t fitCh = fitH / 2;
        const uint32_t fitCw = fitW / 2;
        const uint32_t offCy = offY / 2;
        const uint32_t* xMapUV = m_xMapUV.data();
        for (uint32_t y = 0; y < fitCh; ++y) {
            const uint32_t sy = (y * srcCh) / fitCh;
            const uint8_t* sRow = srcUV + static_cast<size_t>(sy) * srcStride;
            uint8_t* dRow = dstUV + static_cast<size_t>(offCy + y) * dstW + offX;
            for (uint32_t x = 0; x < fitCw; ++x) {
                const uint32_t sOff = xMapUV[x];
                dRow[x * 2] = sRow[sOff];
                dRow[x * 2 + 1] = sRow[sOff + 1];
            }
        }
    }

    void PaceFrame() {
        const bool active = (m_shmPtr && m_shmPtr->active);
        if (active && m_shmPtr->frame_seq != 0 && m_shmPtr->frame_seq != m_lastDeliveredSeq) {
            if (m_qpcFreq.QuadPart != 0) ::QueryPerformanceCounter(&m_lastSampleQpc);
            return;
        }
        if (m_qpcFreq.QuadPart == 0) return;
        LARGE_INTEGER now{};
        ::QueryPerformanceCounter(&now);
        if (m_lastSampleQpc.QuadPart != 0) {
            double targetMs = 1000.0 / static_cast<double>(m_outFps ? m_outFps : 30);
            if (targetMs > 33.4) targetMs = 33.4;
            if (!active) {
                double elapsedMs = static_cast<double>(now.QuadPart - m_lastSampleQpc.QuadPart) * 1000.0 / static_cast<double>(m_qpcFreq.QuadPart);
                double remainMs = targetMs - elapsedMs;
                if (remainMs >= 2.0) {
                    ::Sleep(static_cast<DWORD>(remainMs));
                    ::QueryPerformanceCounter(&now);
                }
            } else {
                for (;;) {
                    double elapsedMs = static_cast<double>(now.QuadPart - m_lastSampleQpc.QuadPart) * 1000.0 / static_cast<double>(m_qpcFreq.QuadPart);
                    double remainMs = targetMs - elapsedMs;
                    if (remainMs <= 0.5) break;
                    if (m_shmPtr && m_shmPtr->active && m_shmPtr->frame_seq != 0 && m_shmPtr->frame_seq != m_lastDeliveredSeq) {
                        break;
                    }
                    ::Sleep(remainMs > 4.0 ? 4 : 1);
                    ::QueryPerformanceCounter(&now);
                }
            }
        }
        m_lastSampleQpc = now;
    }

    static void FillStandbyNv12(BYTE* dst, uint32_t w, uint32_t h) {
        std::memset(dst, 20, w * h);
        std::memset(dst + (w * h), 128, (w * h) / 2);
    }

    std::atomic<ULONG> m_ref{1};
    CRITICAL_SECTION m_cs{};
    DeskLensCamSource* m_parent;
    IMFStreamDescriptor* m_sd;
    IMFMediaEventQueue* m_eventQueue{nullptr};
    HANDLE m_file{nullptr};
    HANDLE m_shm{nullptr};
    const DeskLensVcamShmHeader* m_shmPtr{nullptr};
    MF_STREAM_STATE m_streamState{MF_STREAM_STATE_STOPPED};
    uint32_t m_outWidth{1280};
    uint32_t m_outHeight{720};
    uint32_t m_outFps{30};
    uint64_t m_lastDeliveredSeq{0};
    LARGE_INTEGER m_qpcFreq{};
    LARGE_INTEGER m_lastSampleQpc{};
    bool m_shutdown{false};
    uint32_t m_cachedSrcW{0};
    uint32_t m_cachedSrcH{0};
    uint32_t m_cachedDstW{0};
    uint32_t m_cachedDstH{0};
    uint32_t m_cachedFitW{0};
    uint32_t m_cachedFitH{0};
    uint32_t m_cachedOffX{0};
    uint32_t m_cachedOffY{0};
    std::vector<uint32_t> m_xMapY;
    std::vector<uint32_t> m_xMapUV;
};

DeskLensCamSource::DeskLensCamSource() {
    g_refCount++;
    ::InitializeCriticalSection(&m_cs);
    ::MFCreateEventQueue(&m_eventQueue);

    ::MFCreateAttributes(&m_sourceAttrs, 4);
    if (m_sourceAttrs) {
        m_sourceAttrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        m_sourceAttrs->SetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, L"DeskLens Camera");
    }

    ::MFCreateAttributes(&m_streamAttrs, 4);
    if (m_streamAttrs) {
        m_streamAttrs->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, DESKLENS_PINNAME_VIDEO_CAPTURE);
        m_streamAttrs->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        m_streamAttrs->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
        m_streamAttrs->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, 1);
    }

    IMFMediaType* types[9]{};
    CreateVideoMediaType(1280, 720, 30, &types[0]);
    CreateVideoMediaType(848, 480, 30, &types[1]);
    CreateVideoMediaType(640, 480, 30, &types[2]);
    CreateVideoMediaType(1920, 1080, 30, &types[3]);
    CreateVideoMediaType(1280, 720, 60, &types[4]);
    CreateVideoMediaType(848, 480, 60, &types[5]);
    CreateVideoMediaType(640, 480, 60, &types[6]);
    CreateVideoMediaType(720, 1280, 30, &types[7]);
    CreateVideoMediaType(480, 848, 30, &types[8]);

    DWORD typeCount = 0;
    IMFMediaType* validTypes[9]{};
    for (IMFMediaType* t : types) {
        if (t) validTypes[typeCount++] = t;
    }

    IMFStreamDescriptor* sd = nullptr;
    if (typeCount > 0 && SUCCEEDED(::MFCreateStreamDescriptor(0, typeCount, validTypes, &sd)) && sd) {
        sd->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, DESKLENS_PINNAME_VIDEO_CAPTURE);
        sd->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        sd->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
        sd->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, 1);

        IMFMediaTypeHandler* handler = nullptr;
        if (SUCCEEDED(sd->GetMediaTypeHandler(&handler)) && handler) {
            handler->SetCurrentMediaType(validTypes[0]);
            handler->Release();
        }
        ::MFCreatePresentationDescriptor(1, &sd, &m_pd);
        if (m_pd) m_pd->SelectStream(0);
        m_stream = new DeskLensCamStream(this, sd);
        sd->Release();
    }
    for (IMFMediaType* t : types) {
        if (t) t->Release();
    }
}

DeskLensCamSource::~DeskLensCamSource() {
    Shutdown();
    if (m_stream) m_stream->Release();
    if (m_pd) m_pd->Release();
    if (m_streamAttrs) m_streamAttrs->Release();
    if (m_sourceAttrs) m_sourceAttrs->Release();
    if (m_d3dManager) m_d3dManager->Release();
    if (m_eventQueue) m_eventQueue->Release();
    ::DeleteCriticalSection(&m_cs);
    g_refCount--;
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (::IsEqualIID(riid, DESKLENS_IID_IKsControl)) {
        *ppv = static_cast<IKsControl*>(this);
        AddRef();
        return S_OK;
    }
    static const QITAB qit[] = {
        QITABENT(DeskLensCamSource, IMFMediaSourceEx),
        QITABENT(DeskLensCamSource, IMFMediaSource),
        QITABENT(DeskLensCamSource, IMFMediaEventGenerator),
        QITABENT(DeskLensCamSource, IMFGetService),
        {0}
    };
    return ::QISearch(this, qit, riid, ppv);
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::CreatePresentationDescriptor(IMFPresentationDescriptor** ppPD) {
    if (!ppPD) return E_POINTER;
    return m_pd ? m_pd->Clone(ppPD) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::Start(IMFPresentationDescriptor* pPD, const GUID*, const PROPVARIANT* pvarStartPos) {
    ::EnterCriticalSection(&m_cs);
    if (m_shutdown || !m_stream || !m_eventQueue) {
        ::LeaveCriticalSection(&m_cs);
        return MF_E_SHUTDOWN;
    }

    if (pPD) {
        DWORD count = 0;
        if (SUCCEEDED(pPD->GetStreamDescriptorCount(&count)) && count > 0) {
            BOOL selected = FALSE;
            IMFStreamDescriptor* sd = nullptr;
            if (SUCCEEDED(pPD->GetStreamDescriptorByIndex(0, &selected, &sd)) && sd) {
                IMFMediaTypeHandler* handler = nullptr;
                if (SUCCEEDED(sd->GetMediaTypeHandler(&handler)) && handler) {
                    IMFMediaType* curMt = nullptr;
                    if (SUCCEEDED(handler->GetCurrentMediaType(&curMt)) && curMt) {
                        UINT32 w = 1280, h = 720, num = 30, den = 1;
                        ::MFGetAttributeSize(curMt, MF_MT_FRAME_SIZE, &w, &h);
                        ::MFGetAttributeRatio(curMt, MF_MT_FRAME_RATE, &num, &den);
                        m_stream->SetOutputFormat(w, h, den ? (num / den) : 30);
                        curMt->Release();
                    }
                    handler->Release();
                }
                sd->Release();
            }
        }
    }

    bool firstStart = !m_startedOnce;
    m_startedOnce = true;
    ::LeaveCriticalSection(&m_cs);

    PROPVARIANT var{};
    PropVariantInit(&var);
    if (pvarStartPos) var = *pvarStartPos;
    m_eventQueue->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &var);
    m_eventQueue->QueueEventParamUnk(firstStart ? MENewStream : MEUpdatedStream, GUID_NULL, S_OK, static_cast<IMFMediaStream*>(m_stream));
    m_stream->NotifyStarted(&var);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::Stop() {
    if (m_stream) m_stream->NotifyStopped();
    if (m_eventQueue) m_eventQueue->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::Shutdown() {
    ::EnterCriticalSection(&m_cs);
    if (!m_shutdown) {
        m_shutdown = true;
        if (m_stream) m_stream->ShutdownStream();
        if (m_eventQueue) m_eventQueue->Shutdown();
    }
    ::LeaveCriticalSection(&m_cs);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::GetSourceAttributes(IMFAttributes** ppAttributes) {
    if (!ppAttributes) return E_POINTER;
    if (!m_sourceAttrs) return E_FAIL;
    *ppAttributes = m_sourceAttrs;
    m_sourceAttrs->AddRef();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::GetStreamAttributes(DWORD dwStreamIdentifier, IMFAttributes** ppAttributes) {
    if (!ppAttributes) return E_POINTER;
    if (dwStreamIdentifier != 0 || !m_streamAttrs) return MF_E_INVALIDSTREAMNUMBER;
    *ppAttributes = m_streamAttrs;
    m_streamAttrs->AddRef();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::SetD3DManager(IUnknown* pManager) {
    ::EnterCriticalSection(&m_cs);
    if (m_d3dManager) {
        m_d3dManager->Release();
        m_d3dManager = nullptr;
    }
    if (pManager) {
        m_d3dManager = pManager;
        m_d3dManager->AddRef();
    }
    ::LeaveCriticalSection(&m_cs);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DeskLensCamSource::GetService(REFGUID guidService, REFIID riid, LPVOID* ppvObject) {
    if (!ppvObject) return E_POINTER;
    *ppvObject = nullptr;
    if (::IsEqualGUID(guidService, MF_MEDIASOURCE_SERVICE)) {
        return QueryInterface(riid, ppvObject);
    }
    return MF_E_UNSUPPORTED_SERVICE;
}

class DeskLensCamActivator final : public IMFActivate {
public:
    DeskLensCamActivator() {
        g_refCount++;
        ::InitializeCriticalSection(&m_cs);
        ::MFCreateAttributes(&m_attrs, 4);
    }
    ~DeskLensCamActivator() {
        if (m_source) m_source->Release();
        if (m_attrs) m_attrs->Release();
        ::DeleteCriticalSection(&m_cs);
        g_refCount--;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (::IsEqualIID(riid, IID_IMFMediaSource) || ::IsEqualIID(riid, IID_IMFMediaSourceEx)) {
            return ActivateObject(riid, ppv);
        }
        static const QITAB qit[] = {
            QITABENT(DeskLensCamActivator, IMFActivate),
            QITABENT(DeskLensCamActivator, IMFAttributes),
            {0}
        };
        return ::QISearch(this, qit, riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_ref;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE ActivateObject(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        ::EnterCriticalSection(&m_cs);
        if (!m_source) {
            m_source = new DeskLensCamSource();
        }
        DeskLensCamSource* src = m_source;
        src->AddRef();
        ::LeaveCriticalSection(&m_cs);
        HRESULT hr = src->QueryInterface(riid, ppv);
        src->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE ShutdownObject() override {
        ::EnterCriticalSection(&m_cs);
        if (m_source) {
            m_source->Shutdown();
            m_source->Release();
            m_source = nullptr;
        }
        ::LeaveCriticalSection(&m_cs);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DetachObject() override {
        ::EnterCriticalSection(&m_cs);
        if (m_source) {
            m_source->Release();
            m_source = nullptr;
        }
        ::LeaveCriticalSection(&m_cs);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetItem(REFGUID k, PROPVARIANT* v) override { return m_attrs ? m_attrs->GetItem(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override { return m_attrs ? m_attrs->GetItemType(k, t) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* b) override { return m_attrs ? m_attrs->CompareItem(k, v, b) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE Compare(IMFAttributes* t, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* b) override { return m_attrs ? m_attrs->Compare(t, m, b) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetUINT32(REFGUID k, UINT32* v) override { return m_attrs ? m_attrs->GetUINT32(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetUINT64(REFGUID k, UINT64* v) override { return m_attrs ? m_attrs->GetUINT64(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetDouble(REFGUID k, double* v) override { return m_attrs ? m_attrs->GetDouble(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetGUID(REFGUID k, GUID* v) override { return m_attrs ? m_attrs->GetGUID(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetStringLength(REFGUID k, UINT32* l) override { return m_attrs ? m_attrs->GetStringLength(k, l) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetString(REFGUID k, LPWSTR s, UINT32 c, UINT32* l) override { return m_attrs ? m_attrs->GetString(k, s, c, l) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetAllocatedString(REFGUID k, LPWSTR* s, UINT32* l) override { return m_attrs ? m_attrs->GetAllocatedString(k, s, l) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetBlobSize(REFGUID k, UINT32* l) override { return m_attrs ? m_attrs->GetBlobSize(k, l) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetBlob(REFGUID k, UINT8* b, UINT32 c, UINT32* l) override { return m_attrs ? m_attrs->GetBlob(k, b, c, l) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* l) override { return m_attrs ? m_attrs->GetAllocatedBlob(k, b, l) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetUnknown(REFGUID k, REFIID r, LPVOID* p) override { return m_attrs ? m_attrs->GetUnknown(k, r, p) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetItem(REFGUID k, REFPROPVARIANT v) override { return m_attrs ? m_attrs->SetItem(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE DeleteItem(REFGUID k) override { return m_attrs ? m_attrs->DeleteItem(k) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE DeleteAllItems() override { return m_attrs ? m_attrs->DeleteAllItems() : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetUINT32(REFGUID k, UINT32 v) override { return m_attrs ? m_attrs->SetUINT32(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetUINT64(REFGUID k, UINT64 v) override { return m_attrs ? m_attrs->SetUINT64(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetDouble(REFGUID k, double v) override { return m_attrs ? m_attrs->SetDouble(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetGUID(REFGUID k, REFGUID v) override { return m_attrs ? m_attrs->SetGUID(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetString(REFGUID k, LPCWSTR v) override { return m_attrs ? m_attrs->SetString(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetBlob(REFGUID k, const UINT8* b, UINT32 c) override { return m_attrs ? m_attrs->SetBlob(k, b, c) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetUnknown(REFGUID k, IUnknown* v) override { return m_attrs ? m_attrs->SetUnknown(k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE LockStore() override { return m_attrs ? m_attrs->LockStore() : E_FAIL; }
    HRESULT STDMETHODCALLTYPE UnlockStore() override { return m_attrs ? m_attrs->UnlockStore() : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetCount(UINT32* c) override { return m_attrs ? m_attrs->GetCount(c) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return m_attrs ? m_attrs->GetItemByIndex(i, k, v) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE CopyAllItems(IMFAttributes* d) override { return m_attrs ? m_attrs->CopyAllItems(d) : E_FAIL; }

private:
    std::atomic<ULONG> m_ref{1};
    CRITICAL_SECTION m_cs{};
    IMFAttributes* m_attrs{nullptr};
    DeskLensCamSource* m_source{nullptr};
};

class DeskLensCamFactory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        static const QITAB qit[] = { QITABENT(DeskLensCamFactory, IClassFactory), {0} };
        return ::QISearch(this, qit, riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_ref;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pOuter, REFIID riid, void** ppv) override {
        if (pOuter) return CLASS_E_NOAGGREGATION;
        if (::IsEqualIID(riid, IID_IMFMediaSource) || ::IsEqualIID(riid, IID_IMFMediaSourceEx)) {
            auto* src = new DeskLensCamSource();
            HRESULT hr = src->QueryInterface(riid, ppv);
            src->Release();
            return hr;
        }
        auto* act = new DeskLensCamActivator();
        HRESULT hr = act->QueryInterface(riid, ppv);
        act->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) g_refCount++; else g_refCount--;
        return S_OK;
    }
private:
    std::atomic<ULONG> m_ref{1};
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = hModule;
        ::DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
    return g_refCount.load() == 0 ? S_OK : S_FALSE;
}

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!::IsEqualCLSID(rclsid, CLSID_DeskLensVirtualCameraSource)) return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new DeskLensCamFactory();
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

extern "C" HRESULT __stdcall DllRegisterServer() {
    wchar_t path[MAX_PATH]{};
    ::GetModuleFileNameW(g_module, path, MAX_PATH);
    HKEY hKey = nullptr;
    const wchar_t* subkey = L"SOFTWARE\\Classes\\CLSID\\" DESKLENS_VCAM_CLSID_STR L"\\InprocServer32";
    if (::RegCreateKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return E_ACCESSDENIED;
    }
    ::RegSetValueExW(hKey, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(path), static_cast<DWORD>((::wcslen(path) + 1) * sizeof(wchar_t)));
    const wchar_t* model = L"Both";
    ::RegSetValueExW(hKey, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(model), static_cast<DWORD>((::wcslen(model) + 1) * sizeof(wchar_t)));
    ::RegCloseKey(hKey);
    return S_OK;
}

extern "C" HRESULT __stdcall DllUnregisterServer() {
    ::RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\CLSID\\" DESKLENS_VCAM_CLSID_STR);
    return S_OK;
}
