#pragma once
#include <stdint.h>

#ifdef _WIN32
#  ifdef DESKLENS_VCAM_EXPORTS
#    define DESKLENS_VCAM_API __declspec(dllexport)
#  else
#    define DESKLENS_VCAM_API __declspec(dllimport)
#  endif
#else
#  define DESKLENS_VCAM_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DESKLENS_AUDIO_NATIVE_MIC_ID "__desklens_native_mic__"

typedef struct DeskLensAudioDeviceInfo {
    char id[256];
    char name[128];
    uint32_t is_native_driver;
    uint32_t is_default;
} DeskLensAudioDeviceInfo;

typedef struct DeskLensAudioSession DeskLensAudioSession;

DESKLENS_VCAM_API uint32_t desklens_audio_has_native_mic(void);

DESKLENS_VCAM_API int32_t desklens_audio_list_devices(
    DeskLensAudioDeviceInfo* out_list,
    uint32_t max_count,
    uint32_t* out_count);

DESKLENS_VCAM_API DeskLensAudioSession* desklens_audio_create(
    const char* device_id_utf8,
    uint32_t sample_rate,
    uint32_t channels);

DESKLENS_VCAM_API int32_t desklens_audio_push_pcm16(
    DeskLensAudioSession* session,
    const int16_t* samples,
    uint32_t sample_count);

DESKLENS_VCAM_API void desklens_audio_set_gain(DeskLensAudioSession* session, float gain);
DESKLENS_VCAM_API void desklens_audio_set_muted(DeskLensAudioSession* session, uint32_t muted);
DESKLENS_VCAM_API uint32_t desklens_audio_get_level(DeskLensAudioSession* session);
DESKLENS_VCAM_API void desklens_audio_destroy(DeskLensAudioSession* session);

#ifdef __cplusplus
}
#endif
