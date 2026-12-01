#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <devguid.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#include "../include/desklens_mic_ioctl.h"

namespace {

std::wstring FormatWin32Error(DWORD code) {
    wchar_t* msg = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        code,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msg),
        0,
        nullptr);
    std::wstring out = L"Win32 error " + std::to_wstring(code);
    if (len > 0 && msg) {
        while (len > 0 && (msg[len - 1] == L'\r' || msg[len - 1] == L'\n' || msg[len - 1] == L' ')) {
            msg[--len] = L'\0';
        }
        out += L": ";
        out += msg;
    }
    if (msg) {
        LocalFree(msg);
    }
    return out;
}

bool EqualsIgnoreCase(const wchar_t* a, const wchar_t* b) {
    return a && b && _wcsicmp(a, b) == 0;
}

bool HasHardwareId(HDEVINFO devInfoSet, PSP_DEVINFO_DATA devInfoData, const wchar_t* targetId) {
    DWORD regType = 0;
    DWORD reqSize = 0;
    SetupDiGetDeviceRegistryPropertyW(
        devInfoSet, devInfoData, SPDRP_HARDWAREID, &regType, nullptr, 0, &reqSize);
    if (reqSize == 0) {
        return false;
    }
    std::vector<wchar_t> buf(reqSize / sizeof(wchar_t) + 2, L'\0');
    if (!SetupDiGetDeviceRegistryPropertyW(
            devInfoSet,
            devInfoData,
            SPDRP_HARDWAREID,
            &regType,
            reinterpret_cast<PBYTE>(buf.data()),
            reqSize,
            nullptr)) {
        return false;
    }
    for (const wchar_t* p = buf.data(); *p != L'\0'; p += wcslen(p) + 1) {
        if (EqualsIgnoreCase(p, targetId)) {
            return true;
        }
    }
    return false;
}

bool FindRootDeviceNode(const GUID* classGuid, bool* outExists) {
    *outExists = false;
    HDEVINFO devs = SetupDiGetClassDevsW(
        classGuid, nullptr, nullptr, classGuid ? 0 : DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE) {
        return false;
    }
    SP_DEVINFO_DATA devInfo{};
    devInfo.cbSize = sizeof(devInfo);
    for (DWORD idx = 0; SetupDiEnumDeviceInfo(devs, idx, &devInfo); ++idx) {
        if (HasHardwareId(devs, &devInfo, DESKLENS_MIC_HARDWARE_ID_W)) {
            *outExists = true;
            break;
        }
    }
    SetupDiDestroyDeviceInfoList(devs);
    return true;
}

int CmdStatus() {
    bool nodeExists = false;
    FindRootDeviceNode(nullptr, &nodeExists);

    HANDLE h = CreateFileW(
        DESKLENS_MIC_USER_PATH_W,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        std::wprintf(
            L"DeskLens Virtual Microphone: NOT READY (device node %s, open %s -> %s)\n",
            nodeExists ? L"present" : L"absent",
            DESKLENS_MIC_USER_PATH_W,
            FormatWin32Error(err).c_str());
        return 1;
    }

    DeskLensMicDriverInfo info{};
    DWORD returned = 0;
    BOOL ok = DeviceIoControl(
        h,
        IOCTL_DESKLENS_MIC_GET_INFO,
        nullptr,
        0,
        &info,
        sizeof(info),
        &returned,
        nullptr);
    CloseHandle(h);

    if (!ok || returned < sizeof(info)) {
        std::wprintf(L"DeskLens Virtual Microphone: device opened, IOCTL query failed (%s)\n",
            FormatWin32Error(GetLastError()).c_str());
        return 1;
    }

    std::wprintf(
        L"DeskLens Virtual Microphone: ACTIVE (v%u, %u Hz, %u ch, %u-bit, ring=%u bytes, buffered=%u bytes, stream=%s, written=%llu bytes)\n",
        info.version,
        info.sample_rate,
        info.channels,
        info.bits_per_sample,
        info.buffer_bytes,
        info.buffered_bytes,
        info.stream_active ? L"running" : L"idle",
        info.bytes_written);
    return 0;
}

int CmdInstall(const wchar_t* infArg) {
    wchar_t fullInfPath[MAX_PATH]{};
    DWORD len = GetFullPathNameW(infArg, MAX_PATH, fullInfPath, nullptr);
    if (len == 0 || len >= MAX_PATH || GetFileAttributesW(fullInfPath) == INVALID_FILE_ATTRIBUTES) {
        std::fwprintf(stderr, L"INF file not found: %s\n", infArg);
        return 2;
    }

    GUID classGuid{};
    wchar_t className[MAX_CLASS_NAME_LEN]{};
    if (!SetupDiGetINFClassW(fullInfPath, &classGuid, className, MAX_CLASS_NAME_LEN, nullptr)) {
        std::fwprintf(stderr, L"SetupDiGetINFClassW failed: %s\n",
            FormatWin32Error(GetLastError()).c_str());
        return 3;
    }

    bool nodeExists = false;
    if (!FindRootDeviceNode(&classGuid, &nodeExists)) {
        std::fwprintf(stderr, L"Failed to enumerate devices: %s\n",
            FormatWin32Error(GetLastError()).c_str());
        return 4;
    }

    if (!nodeExists) {
        HDEVINFO devInfoSet = SetupDiCreateDeviceInfoList(&classGuid, nullptr);
        if (devInfoSet == INVALID_HANDLE_VALUE) {
            std::fwprintf(stderr, L"SetupDiCreateDeviceInfoList failed: %s\n",
                FormatWin32Error(GetLastError()).c_str());
            return 5;
        }

        SP_DEVINFO_DATA devInfoData{};
        devInfoData.cbSize = sizeof(devInfoData);
        if (!SetupDiCreateDeviceInfoW(
                devInfoSet,
                className,
                &classGuid,
                nullptr,
                nullptr,
                DICD_GENERATE_ID,
                &devInfoData)) {
            DWORD err = GetLastError();
            SetupDiDestroyDeviceInfoList(devInfoSet);
            std::fwprintf(stderr, L"SetupDiCreateDeviceInfoW failed: %s\n",
                FormatWin32Error(err).c_str());
            return 6;
        }

        // MULTI_SZ hardware ID list terminated by two L'\0' characters
        const wchar_t hwId[] = L"ROOT\\DeskLensMic\0";
        if (!SetupDiSetDeviceRegistryPropertyW(
                devInfoSet,
                &devInfoData,
                SPDRP_HARDWAREID,
                reinterpret_cast<const BYTE*>(hwId),
                sizeof(hwId))) {
            DWORD err = GetLastError();
            SetupDiDestroyDeviceInfoList(devInfoSet);
            std::fwprintf(stderr, L"SetupDiSetDeviceRegistryPropertyW failed: %s\n",
                FormatWin32Error(err).c_str());
            return 7;
        }

        if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfoSet, &devInfoData)) {
            DWORD err = GetLastError();
            SetupDiDestroyDeviceInfoList(devInfoSet);
            std::fwprintf(stderr, L"DIF_REGISTERDEVICE failed: %s\n",
                FormatWin32Error(err).c_str());
            return 8;
        }

        SetupDiDestroyDeviceInfoList(devInfoSet);
    }

    BOOL rebootRequired = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(
            nullptr,
            DESKLENS_MIC_HARDWARE_ID_W,
            fullInfPath,
            INSTALLFLAG_FORCE,
            &rebootRequired)) {
        DWORD err = GetLastError();
        std::fwprintf(stderr, L"UpdateDriverForPlugAndPlayDevicesW failed: %s\n",
            FormatWin32Error(err).c_str());
        return 9;
    }

    std::wprintf(L"Installed DeskLens Virtual Microphone driver%s.\n",
        rebootRequired ? L" (reboot required)" : L"");
    return 0;
}

int CmdUninstall() {
    HDEVINFO devs = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE) {
        std::fwprintf(stderr, L"SetupDiGetClassDevsW failed: %s\n",
            FormatWin32Error(GetLastError()).c_str());
        return 10;
    }

    SP_DEVINFO_DATA devInfo{};
    devInfo.cbSize = sizeof(devInfo);
    DWORD removed = 0;
    int exitCode = 0;

    for (DWORD idx = 0; SetupDiEnumDeviceInfo(devs, idx, &devInfo); ++idx) {
        if (!HasHardwareId(devs, &devInfo, DESKLENS_MIC_HARDWARE_ID_W)) {
            continue;
        }
        if (!SetupDiCallClassInstaller(DIF_REMOVE, devs, &devInfo)) {
            std::fwprintf(stderr, L"DIF_REMOVE failed: %s\n",
                FormatWin32Error(GetLastError()).c_str());
            exitCode = 11;
        } else {
            ++removed;
        }
    }

    SetupDiDestroyDeviceInfoList(devs);
    std::wprintf(L"Removed %lu DeskLens Virtual Microphone device node(s).\n", removed);
    return exitCode;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::fwprintf(stderr,
            L"Usage:\n"
            L"  desklens_mic_install.exe install <path-to-desklens_mic.inf>\n"
            L"  desklens_mic_install.exe uninstall\n"
            L"  desklens_mic_install.exe status\n");
        return 1;
    }

    if (EqualsIgnoreCase(argv[1], L"status")) {
        return CmdStatus();
    }
    if (EqualsIgnoreCase(argv[1], L"install")) {
        if (argc < 3) {
            std::fwprintf(stderr, L"Missing INF path argument.\n");
            return 1;
        }
        return CmdInstall(argv[2]);
    }
    if (EqualsIgnoreCase(argv[1], L"uninstall")) {
        return CmdUninstall();
    }

    std::fwprintf(stderr, L"Unknown command: %s\n", argv[1]);
    return 1;
}
