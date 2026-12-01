#include "desklens_audio.h"
#include "desklens_mic_ioctl.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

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

std::string WideToUtf8(const wchar_t* src) {
    if (!src || !src[0]) return {};
    int needed = ::WideCharToMultiByte(CP_UTF8, 0, src, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, src, -1, &out[0], needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const char* src) {
    if (!src || !src[0]) return {};
    int needed = ::MultiByteToWideChar(CP_UTF8, 0, src, -1, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, src, -1, &out[0], needed);
    return out;
}

bool ContainsCaseInsensitive(const std::string& haystack, const char* needle) {
    if (!needle || !needle[0]) return false;
    std::string low;
    low.reserve(haystack.size());
    for (unsigned char c : haystack) {
        low.push_back(static_cast<char>(std::tolower(c)));
    }
    return low.find(needle) != std::string::npos;
}

bool IsVirtualCableName(const std::string& name) {
    return ContainsCaseInsensitive(name, "cable input") ||
           ContainsCaseInsensitive(name, "vb-audio") ||
           ContainsCaseInsensitive(name, "voicemeeter") ||
           ContainsCaseInsensitive(name, "virtual");
}

HANDLE OpenNativeMicHandle(DWORD desiredAccess) {
    HANDLE h = ::CreateFileW(
        DESKLENS_MIC_USER_PATH_W,
        desiredAccess,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return nullptr;
    }

    DeskLensMicDriverInfo info{};
    DWORD returned = 0;
    BOOL ok = ::DeviceIoControl(
        h,
        IOCTL_DESKLENS_MIC_GET_INFO,
        nullptr,
        0,
        &info,
        sizeof(info),
        &returned,
        nullptr);
    if (!ok || returned < sizeof(info) || info.version != DESKLENS_MIC_PROTOCOL_VERSION) {
        ::CloseHandle(h);
        return nullptr;
    }
    return h;
}

bool ProbeNativeMicDriver() {
    HANDLE h = OpenNativeMicHandle(GENERIC_READ);
    if (!h) {
        return false;
    }
    ::CloseHandle(h);
    return true;
}

uint32_t ScaleAndMeasurePcm(
    const int16_t* inSamples,
    int16_t* outSamples,
    size_t totalSamples,
    size_t activeSamples,
    float gainValue) {
    double sumSq = 0.0;
    for (size_t i = 0; i < totalSamples; ++i) {
        float s = static_cast<float>(inSamples[i]) * gainValue;
        if (s > 32767.0f) s = 32767.0f;
        else if (s < -32768.0f) s = -32768.0f;
        const int16_t clamped = static_cast<int16_t>(s);
        outSamples[i] = clamped;
        if (i < activeSamples) {
            const double norm = static_cast<double>(clamped) / 32768.0;
            sumSq += norm * norm;
        }
    }
    if (activeSamples == 0) {
        return 0;
    }
    const double rms = std::sqrt(sumSq / static_cast<double>(activeSamples));
    return static_cast<uint32_t>((std::min)(100.0, rms * 260.0));
}

std::vector<DeskLensAudioDeviceInfo> EnumerateRenderDevices() {
    std::vector<DeskLensAudioDeviceInfo> result;

    if (ProbeNativeMicDriver()) {
        DeskLensAudioDeviceInfo nativeInfo{};
        std::snprintf(nativeInfo.id, sizeof(nativeInfo.id), "%s", DESKLENS_AUDIO_NATIVE_MIC_ID);
        std::snprintf(nativeInfo.name, sizeof(nativeInfo.name), "DeskLens Microphone (Native Driver)");
        nativeInfo.is_virtual_cable = 1u;
        nativeInfo.is_default = 0u;
        result.push_back(nativeInfo);
    }

    HRESULT hrCo = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool shouldUninit = SUCCEEDED(hrCo);

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = ::CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || !enumerator) {
        if (shouldUninit) ::CoUninitialize();
        return result;
    }

    std::wstring defaultId;
    {
        ComPtr<IMMDevice> defDev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &defDev)) && defDev) {
            LPWSTR idW = nullptr;
            if (SUCCEEDED(defDev->GetId(&idW)) && idW) {
                defaultId = idW;
                ::CoTaskMemFree(idW);
            }
        }
    }

    ComPtr<IMMDeviceCollection> coll;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
        UINT count = 0;
        coll->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(coll->Item(i, &dev)) || !dev) continue;

            LPWSTR idW = nullptr;
            if (FAILED(dev->GetId(&idW)) || !idW) continue;
            std::wstring idWide(idW);
            std::string idUtf8 = WideToUtf8(idW);
            ::CoTaskMemFree(idW);

            std::string friendly = idUtf8;
            ComPtr<IPropertyStore> props;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
                PROPVARIANT var{};
                ::PropVariantInit(&var);
                if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
                    friendly = WideToUtf8(var.pwszVal);
                }
                ::PropVariantClear(&var);
            }

            DeskLensAudioDeviceInfo info{};
            std::snprintf(info.id, sizeof(info.id), "%s", idUtf8.c_str());
            std::snprintf(info.name, sizeof(info.name), "%s", friendly.c_str());
            info.is_virtual_cable = IsVirtualCableName(friendly) ? 1u : 0u;
            info.is_default = (!defaultId.empty() && defaultId == idWide) ? 1u : 0u;
            result.push_back(info);
        }
    }

    if (shouldUninit) ::CoUninitialize();
    return result;
}

} // namespace

struct DeskLensAudioSession {
    uint32_t sample_rate{48000};
    uint32_t channels{1};
    std::string device_id;

    std::atomic<bool> running{false};
    std::atomic<float> gain{1.0f};
    std::atomic<bool> muted{false};
    std::atomic<uint32_t> level{0};

    bool use_native_driver{false};
    HANDLE native_handle{nullptr};
    std::mutex native_mutex;
    std::vector<int16_t> native_scratch;

    HANDLE stop_event{nullptr};
    HANDLE buffer_event{nullptr};
    std::thread render_thread;

    std::mutex ring_mutex;
    std::vector<int16_t> ring;
    size_t ring_head{0};
    size_t ring_tail{0};
    size_t ring_count{0};
    size_t ring_cap{9600}; // 200 ms @ 48kHz mono

    void InitRing(uint32_t sr, uint32_t ch) {
        sample_rate = sr ? sr : 48000;
        channels = ch ? ch : 1;
        ring_cap = (static_cast<size_t>(sample_rate) * channels) / 5; // 200 ms
        if (ring_cap < 4096) ring_cap = 4096;
        ring.assign(ring_cap, 0);
        ring_head = 0;
        ring_tail = 0;
        ring_count = 0;
    }

    void PushSamples(const int16_t* samples, uint32_t sample_count) {
        if (!samples || sample_count == 0) return;
        const size_t maxLatencySamples = (static_cast<size_t>(sample_rate) * channels * 80) / 1000;

        std::lock_guard<std::mutex> lock(ring_mutex);
        if (sample_count >= ring_cap) {
            // Keep only the newest tail that fits
            samples += (sample_count - ring_cap);
            sample_count = static_cast<uint32_t>(ring_cap);
            ring_head = 0;
            ring_tail = 0;
            ring_count = 0;
        }
        for (uint32_t i = 0; i < sample_count; ++i) {
            if (ring_count == ring_cap) {
                ring_tail = (ring_tail + 1) % ring_cap;
                --ring_count;
            }
            ring[ring_head] = samples[i];
            ring_head = (ring_head + 1) % ring_cap;
            ++ring_count;
        }
        // Trim latency if buffer exceeds ~80 ms
        if (ring_count > maxLatencySamples) {
            size_t excess = ring_count - (maxLatencySamples / 2);
            ring_tail = (ring_tail + excess) % ring_cap;
            ring_count -= excess;
        }
    }

    size_t PopSamples(int16_t* dst, size_t max_samples) {
        std::lock_guard<std::mutex> lock(ring_mutex);
        const size_t n = (std::min)(max_samples, ring_count);
        for (size_t i = 0; i < n; ++i) {
            dst[i] = ring[ring_tail];
            ring_tail = (ring_tail + 1) % ring_cap;
        }
        ring_count -= n;
        return n;
    }

    void RenderLoop() {
        HRESULT hrCo = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool shouldUninit = SUCCEEDED(hrCo);

        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> renderClient;

        HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator));

        if (SUCCEEDED(hr) && enumerator) {
            std::wstring devIdW = Utf8ToWide(device_id.c_str());
            hr = enumerator->GetDevice(devIdW.c_str(), &device);
        }
        if (SUCCEEDED(hr) && device) {
            hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
        }

        WAVEFORMATEX wfx{};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = static_cast<WORD>(channels);
        wfx.nSamplesPerSec = sample_rate;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = static_cast<WORD>(channels * 2);
        wfx.nAvgBytesPerSec = sample_rate * wfx.nBlockAlign;

        const DWORD streamFlags =
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
            AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        const REFERENCE_TIME bufDuration = 400000; // 40 ms in 100-ns units

        if (SUCCEEDED(hr) && client) {
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, bufDuration, 0, &wfx, nullptr);
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->SetEventHandle(buffer_event);
        }
        UINT32 bufferFrameCount = 0;
        if (SUCCEEDED(hr) && client) {
            hr = client->GetBufferSize(&bufferFrameCount);
        }
        if (SUCCEEDED(hr) && client) {
            hr = client->GetService(IID_PPV_ARGS(&renderClient));
        }

        if (FAILED(hr) || !client || !renderClient || bufferFrameCount == 0) {
            running.store(false);
            if (shouldUninit) ::CoUninitialize();
            return;
        }

        // Prime initial silence buffer before Start()
        {
            BYTE* pData = nullptr;
            if (SUCCEEDED(renderClient->GetBuffer(bufferFrameCount, &pData)) && pData) {
                std::memset(pData, 0, static_cast<size_t>(bufferFrameCount) * wfx.nBlockAlign);
                renderClient->ReleaseBuffer(bufferFrameCount, AUDCLNT_BUFFERFLAGS_SILENT);
            }
        }

        if (FAILED(client->Start())) {
            running.store(false);
            if (shouldUninit) ::CoUninitialize();
            return;
        }

        std::vector<int16_t> temp(static_cast<size_t>(bufferFrameCount) * channels);
        HANDLE waitHandles[2] = {stop_event, buffer_event};

        while (running.load(std::memory_order_relaxed)) {
            DWORD waitRes = ::WaitForMultipleObjects(2, waitHandles, FALSE, 250);
            if (waitRes == WAIT_OBJECT_0 || !running.load(std::memory_order_relaxed)) {
                break;
            }

            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) {
                break;
            }
            if (padding >= bufferFrameCount) {
                continue;
            }
            const UINT32 availFrames = bufferFrameCount - padding;
            const size_t wantedSamples = static_cast<size_t>(availFrames) * channels;
            if (temp.size() < wantedSamples) {
                temp.resize(wantedSamples);
            }

            const size_t popped = PopSamples(temp.data(), wantedSamples);
            BYTE* pData = nullptr;
            if (FAILED(renderClient->GetBuffer(availFrames, &pData)) || !pData) {
                continue;
            }

            const bool isMuted = muted.load(std::memory_order_relaxed);
            const float g = gain.load(std::memory_order_relaxed);

            if (popped == 0 || isMuted) {
                std::memset(pData, 0, wantedSamples * sizeof(int16_t));
                renderClient->ReleaseBuffer(availFrames, AUDCLNT_BUFFERFLAGS_SILENT);
                level.store(0, std::memory_order_relaxed);
                continue;
            }

            if (popped < wantedSamples) {
                std::memset(temp.data() + popped, 0, (wantedSamples - popped) * sizeof(int16_t));
            }

            int16_t* outSamples = reinterpret_cast<int16_t*>(pData);
            const uint32_t pct = ScaleAndMeasurePcm(
                temp.data(), outSamples, wantedSamples, popped, g);

            renderClient->ReleaseBuffer(availFrames, 0);
            level.store(pct, std::memory_order_relaxed);
        }

        client->Stop();
        level.store(0, std::memory_order_relaxed);
        if (shouldUninit) ::CoUninitialize();
    }

    int32_t PushNativePcm(const int16_t* samples, uint32_t sample_count) {
        std::lock_guard<std::mutex> lock(native_mutex);
        if (!native_handle || !running.load(std::memory_order_relaxed)) {
            return -2;
        }

        size_t monoCount = sample_count;
        if (channels == 2) {
            monoCount = sample_count / 2;
        }
        if (monoCount == 0) {
            return 0;
        }

        native_scratch.resize(monoCount);
        const bool isMuted = muted.load(std::memory_order_relaxed);
        if (isMuted) {
            std::fill(native_scratch.begin(), native_scratch.end(), int16_t{0});
            level.store(0, std::memory_order_relaxed);
        } else {
            const float g = gain.load(std::memory_order_relaxed);
            if (channels == 2) {
                for (size_t i = 0; i < monoCount; ++i) {
                    const int32_t avg = (static_cast<int32_t>(samples[i * 2]) +
                                         static_cast<int32_t>(samples[i * 2 + 1])) / 2;
                    native_scratch[i] = static_cast<int16_t>(avg);
                }
                const uint32_t pct = ScaleAndMeasurePcm(
                    native_scratch.data(), native_scratch.data(), monoCount, monoCount, g);
                level.store(pct, std::memory_order_relaxed);
            } else {
                const uint32_t pct = ScaleAndMeasurePcm(
                    samples, native_scratch.data(), monoCount, monoCount, g);
                level.store(pct, std::memory_order_relaxed);
            }
        }

        DWORD bytesWritten = 0;
        BOOL ok = ::DeviceIoControl(
            native_handle,
            IOCTL_DESKLENS_MIC_WRITE_PCM,
            native_scratch.data(),
            static_cast<DWORD>(monoCount * sizeof(int16_t)),
            nullptr,
            0,
            &bytesWritten,
            nullptr);
        if (!ok) {
            running.store(false);
            level.store(0, std::memory_order_relaxed);
            return -2;
        }
        return 0;
    }

    ~DeskLensAudioSession() {
        running.store(false);
        if (stop_event) ::SetEvent(stop_event);
        if (render_thread.joinable()) render_thread.join();
        if (stop_event) ::CloseHandle(stop_event);
        if (buffer_event) ::CloseHandle(buffer_event);
        std::lock_guard<std::mutex> lock(native_mutex);
        if (native_handle) {
            ::CloseHandle(native_handle);
            native_handle = nullptr;
        }
    }
};

extern "C" {

DESKLENS_VCAM_API uint32_t desklens_audio_has_native_mic(void) {
    return ProbeNativeMicDriver() ? 1u : 0u;
}

DESKLENS_VCAM_API int32_t desklens_audio_list_devices(
    DeskLensAudioDeviceInfo* out_list,
    uint32_t max_count,
    uint32_t* out_count) {
    auto devices = EnumerateRenderDevices();
    const uint32_t total = static_cast<uint32_t>(devices.size());
    if (out_count) *out_count = total;
    if (out_list && max_count > 0) {
        const uint32_t toCopy = (std::min)(total, max_count);
        for (uint32_t i = 0; i < toCopy; ++i) {
            out_list[i] = devices[i];
        }
    }
    return 0;
}

DESKLENS_VCAM_API DeskLensAudioSession* desklens_audio_create(
    const char* device_id_utf8,
    uint32_t sample_rate,
    uint32_t channels) {
    const bool explicitId = (device_id_utf8 && device_id_utf8[0] != '\0');
    const bool wantsNative = explicitId && (std::strcmp(device_id_utf8, DESKLENS_AUDIO_NATIVE_MIC_ID) == 0);

    if (wantsNative || !explicitId) {
        HANDLE nativeHandle = OpenNativeMicHandle(GENERIC_READ | GENERIC_WRITE);
        if (nativeHandle) {
            DWORD bytesReturned = 0;
            ::DeviceIoControl(
                nativeHandle,
                IOCTL_DESKLENS_MIC_RESET,
                nullptr,
                0,
                nullptr,
                0,
                &bytesReturned,
                nullptr);

            auto* s = new DeskLensAudioSession();
            s->sample_rate = sample_rate ? sample_rate : 48000;
            s->channels = channels ? channels : 1;
            s->device_id = DESKLENS_AUDIO_NATIVE_MIC_ID;
            s->use_native_driver = true;
            s->native_handle = nativeHandle;
            s->running.store(true);
            return s;
        }
        if (wantsNative) {
            return nullptr;
        }
    }

    std::string chosenId;
    if (explicitId) {
        chosenId = device_id_utf8;
    } else {
        // Auto fallback: select the first virtual audio cable (never physical speakers)
        auto devices = EnumerateRenderDevices();
        for (const auto& d : devices) {
            if (d.is_virtual_cable && std::strcmp(d.id, DESKLENS_AUDIO_NATIVE_MIC_ID) != 0) {
                chosenId = d.id;
                break;
            }
        }
        if (chosenId.empty()) {
            return nullptr;
        }
    }

    auto* s = new DeskLensAudioSession();
    s->device_id = chosenId;
    s->InitRing(sample_rate ? sample_rate : 48000, channels ? channels : 1);
    s->stop_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    s->buffer_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!s->stop_event || !s->buffer_event) {
        delete s;
        return nullptr;
    }

    s->running.store(true);
    s->render_thread = std::thread([s]() { s->RenderLoop(); });
    return s;
}

DESKLENS_VCAM_API int32_t desklens_audio_push_pcm16(
    DeskLensAudioSession* session,
    const int16_t* samples,
    uint32_t sample_count) {
    if (!session || !samples || sample_count == 0) return -1;
    if (!session->running.load(std::memory_order_relaxed)) return -2;
    if (session->use_native_driver) {
        return session->PushNativePcm(samples, sample_count);
    }
    session->PushSamples(samples, sample_count);
    return 0;
}

DESKLENS_VCAM_API void desklens_audio_set_gain(DeskLensAudioSession* session, float gain) {
    if (!session) return;
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 4.0f) gain = 4.0f;
    session->gain.store(gain, std::memory_order_relaxed);
}

DESKLENS_VCAM_API void desklens_audio_set_muted(DeskLensAudioSession* session, uint32_t muted) {
    if (!session) return;
    session->muted.store(muted != 0, std::memory_order_relaxed);
}

DESKLENS_VCAM_API uint32_t desklens_audio_get_level(DeskLensAudioSession* session) {
    if (!session) return 0;
    return session->level.load(std::memory_order_relaxed);
}

DESKLENS_VCAM_API void desklens_audio_destroy(DeskLensAudioSession* session) {
    delete session;
}

} // extern "C"
