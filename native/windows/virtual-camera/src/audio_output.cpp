#include "desklens_audio.h"
#include "desklens_mic_ioctl.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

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
    size_t sampleCount,
    float gainValue) {
    double sumSq = 0.0;
    for (size_t i = 0; i < sampleCount; ++i) {
        float s = static_cast<float>(inSamples[i]) * gainValue;
        if (s > 32767.0f) s = 32767.0f;
        else if (s < -32768.0f) s = -32768.0f;
        const int16_t clamped = static_cast<int16_t>(s);
        outSamples[i] = clamped;
        const double norm = static_cast<double>(clamped) / 32768.0;
        sumSq += norm * norm;
    }
    if (sampleCount == 0) {
        return 0;
    }
    const double rms = std::sqrt(sumSq / static_cast<double>(sampleCount));
    return static_cast<uint32_t>((std::min)(100.0, rms * 260.0));
}

} // namespace

struct DeskLensAudioSession {
    uint32_t sample_rate{DESKLENS_MIC_SAMPLE_RATE};
    uint32_t channels{DESKLENS_MIC_CHANNELS};

    std::atomic<bool> running{false};
    std::atomic<float> gain{1.0f};
    std::atomic<bool> muted{false};
    std::atomic<uint32_t> level{0};

    HANDLE native_handle{nullptr};
    std::mutex native_mutex;
    std::vector<int16_t> native_scratch;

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
                    native_scratch.data(), native_scratch.data(), monoCount, g);
                level.store(pct, std::memory_order_relaxed);
            } else {
                const uint32_t pct = ScaleAndMeasurePcm(
                    samples, native_scratch.data(), monoCount, g);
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
    const bool ready = ProbeNativeMicDriver();
    const uint32_t total = ready ? 1u : 0u;
    if (out_count) *out_count = total;
    if (ready && out_list && max_count > 0) {
        DeskLensAudioDeviceInfo info{};
        std::snprintf(info.id, sizeof(info.id), "%s", DESKLENS_AUDIO_NATIVE_MIC_ID);
        std::snprintf(info.name, sizeof(info.name), "DeskLens Microphone");
        info.is_native_driver = 1u;
        info.is_default = 0u;
        out_list[0] = info;
    }
    return 0;
}

DESKLENS_VCAM_API DeskLensAudioSession* desklens_audio_create(
    const char* device_id_utf8,
    uint32_t sample_rate,
    uint32_t channels) {
    (void)device_id_utf8;
    HANDLE nativeHandle = OpenNativeMicHandle(GENERIC_READ | GENERIC_WRITE);
    if (!nativeHandle) {
        return nullptr;
    }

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
    s->sample_rate = sample_rate ? sample_rate : DESKLENS_MIC_SAMPLE_RATE;
    s->channels = channels ? channels : DESKLENS_MIC_CHANNELS;
    s->native_handle = nativeHandle;
    s->running.store(true);
    return s;
}

DESKLENS_VCAM_API int32_t desklens_audio_push_pcm16(
    DeskLensAudioSession* session,
    const int16_t* samples,
    uint32_t sample_count) {
    if (!session || !samples || sample_count == 0) return -1;
    if (!session->running.load(std::memory_order_relaxed)) return -2;
    return session->PushNativePcm(samples, sample_count);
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
