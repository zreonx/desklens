#pragma once

#if defined(_KERNEL_MODE)
#include <ntddk.h>
#include <windef.h>
#else
#include <windows.h>
#include <winioctl.h>
#include <stdint.h>
#endif

#ifndef FILE_DEVICE_SOUND
#define FILE_DEVICE_SOUND 0x0000001D
#endif

#define DESKLENS_MIC_PROTOCOL_VERSION   1u
#define DESKLENS_MIC_SAMPLE_RATE        48000u
#define DESKLENS_MIC_CHANNELS           1u
#define DESKLENS_MIC_BITS_PER_SAMPLE    16u
#define DESKLENS_MIC_BLOCK_ALIGN        2u
#define DESKLENS_MIC_BYTES_PER_SEC      (DESKLENS_MIC_SAMPLE_RATE * DESKLENS_MIC_BLOCK_ALIGN)

/* 200 ms kernel ring buffer (mono 48 kHz PCM16 = 19,200 bytes) */
#define DESKLENS_MIC_RING_CAPACITY      (DESKLENS_MIC_BYTES_PER_SEC / 5u)
/* Keep tail latency bounded under ~80 ms when bursting */
#define DESKLENS_MIC_MAX_LATENCY_BYTES  ((DESKLENS_MIC_BYTES_PER_SEC * 80u) / 1000u)

#define DESKLENS_MIC_HARDWARE_ID_A      "ROOT\\DeskLensMic"
#define DESKLENS_MIC_HARDWARE_ID_W      L"ROOT\\DeskLensMic"

#define DESKLENS_MIC_NT_DEVICE_NAME_W   L"\\Device\\DeskLensMic"
#define DESKLENS_MIC_DOS_DEVICE_NAME_W  L"\\DosDevices\\DeskLensMic"
#define DESKLENS_MIC_USER_PATH_A        "\\\\.\\DeskLensMic"
#define DESKLENS_MIC_USER_PATH_W        L"\\\\.\\DeskLensMic"

#define IOCTL_DESKLENS_MIC_WRITE_PCM \
    CTL_CODE(FILE_DEVICE_SOUND, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_DESKLENS_MIC_RESET \
    CTL_CODE(FILE_DEVICE_SOUND, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define IOCTL_DESKLENS_MIC_GET_INFO \
    CTL_CODE(FILE_DEVICE_SOUND, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DeskLensMicDriverInfo {
    unsigned int version;
    unsigned int sample_rate;
    unsigned int channels;
    unsigned int bits_per_sample;
    unsigned int buffer_bytes;
    unsigned int buffered_bytes;
    unsigned int stream_active;
    unsigned int reserved;
    unsigned long long bytes_written;
    unsigned long long bytes_dropped_overflow;
    unsigned long long underruns;
} DeskLensMicDriverInfo;

#ifdef __cplusplus
}
#endif
