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

typedef struct DeskLensVcamCaps {
    uint32_t mf_api_available;
    uint32_t com_source_registered;
    uint32_t h264_decoder_available;
    char decoder_name[128];
    char note[256];
} DeskLensVcamCaps;

typedef struct DeskLensVcamSession DeskLensVcamSession;

DESKLENS_VCAM_API int32_t desklens_vcam_probe(DeskLensVcamCaps* out_caps);

DESKLENS_VCAM_API DeskLensVcamSession* desklens_vcam_create(uint32_t width, uint32_t height, uint32_t fps);

// Starts the Windows 11 IMFVirtualCamera device when registered; always enables shared-memory NV12 publishing.
DESKLENS_VCAM_API int32_t desklens_vcam_start(DeskLensVcamSession* session, uint32_t* out_os_camera_active);

// Decodes an Annex-B H.264 packet into NV12 and writes it to shared memory.
// Returns 1 if a decoded NV12 frame was published, 0 if decoder needs more input, < 0 on error.
DESKLENS_VCAM_API int32_t desklens_vcam_push_h264(
    DeskLensVcamSession* session,
    const uint8_t* nal_data,
    uint32_t nal_size,
    uint64_t timestamp_us,
    uint64_t* out_decode_us);

DESKLENS_VCAM_API int32_t desklens_vcam_push_h264_ex(
    DeskLensVcamSession* session,
    const uint8_t* nal_data,
    uint32_t nal_size,
    uint64_t timestamp_us,
    uint32_t rotation_deg,
    uint32_t mirror_x,
    uint64_t* out_decode_us);

DESKLENS_VCAM_API int32_t desklens_vcam_push_nv12(
    DeskLensVcamSession* session,
    const uint8_t* nv12_data,
    uint32_t nv12_size,
    uint32_t width,
    uint32_t height,
    uint64_t timestamp_us);

DESKLENS_VCAM_API void desklens_vcam_set_standby(DeskLensVcamSession* session);
DESKLENS_VCAM_API int32_t desklens_vcam_last_hr(DeskLensVcamSession* session);
DESKLENS_VCAM_API void desklens_vcam_stop(DeskLensVcamSession* session);
DESKLENS_VCAM_API void desklens_vcam_destroy(DeskLensVcamSession* session);

#ifdef __cplusplus
}
#endif
