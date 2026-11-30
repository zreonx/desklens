#pragma once
#include <stdint.h>
#ifdef _WIN32
#include <windows.h>
#endif

// {D35C1E45-7A2B-4F11-9C08-4445534B4C45}
#define DESKLENS_VCAM_CLSID_STR L"{D35C1E45-7A2B-4F11-9C08-4445534B4C45}"
#define DESKLENS_VCAM_MAGIC 0x444C5643u // "DLVC"
#define DESKLENS_VCAM_MAX_WIDTH 3840u
#define DESKLENS_VCAM_MAX_HEIGHT 2160u
#define DESKLENS_VCAM_MAX_NV12_BYTES ((DESKLENS_VCAM_MAX_WIDTH * DESKLENS_VCAM_MAX_HEIGHT * 3u) / 2u)

#pragma pack(push, 1)
typedef struct DeskLensVcamShmHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t active;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t frame_seq;
    uint64_t timestamp_us;
    uint32_t nv12_size;
} DeskLensVcamShmHeader;
#pragma pack(pop)

#define DESKLENS_VCAM_SHM_TOTAL_BYTES (sizeof(DeskLensVcamShmHeader) + DESKLENS_VCAM_MAX_NV12_BYTES)

#ifdef _WIN32
inline void DeskLensGetVcamShmPaths(wchar_t* outDir, size_t dirChars, wchar_t* outFile, size_t fileChars) {
    wchar_t base[MAX_PATH]{};
    DWORD n = ::ExpandEnvironmentStringsW(L"%ProgramData%", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH || base[0] == L'%') {
        ::lstrcpynW(base, L"C:\\ProgramData", MAX_PATH);
    }
    if (outDir && dirChars > 0) {
        ::lstrcpynW(outDir, base, static_cast<int>(dirChars));
        size_t len = ::wcslen(outDir);
        ::lstrcpynW(outDir + len, L"\\DeskLens", static_cast<int>(dirChars - len));
    }
    if (outFile && fileChars > 0) {
        ::lstrcpynW(outFile, base, static_cast<int>(fileChars));
        size_t len = ::wcslen(outFile);
        ::lstrcpynW(outFile + len, L"\\DeskLens\\vcam_frame.bin", static_cast<int>(fileChars - len));
    }
}
#endif
