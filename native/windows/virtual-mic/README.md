# DeskLens Standalone Virtual Microphone Driver (`desklens_mic.sys`)

DeskLens includes its own WDM PortCls WaveRT kernel-mode virtual microphone driver (`ROOT\DeskLensMic`) so Windows apps (Discord, OBS, Teams, Chrome, etc.) see a standalone **"DeskLens Microphone"** recording endpoint with no third-party virtual audio cable required.

## Architecture

- **`include/desklens_mic_ioctl.h`** — Shared kernel/user IOCTL contract (`\\.\DeskLensMic`, `IOCTL_DESKLENS_MIC_WRITE_PCM`, `IOCTL_DESKLENS_MIC_RESET`, `IOCTL_DESKLENS_MIC_GET_INFO`, `DeskLensMicDriverInfo`).
- **`src/desklens_mic.h` & `src/desklens_mic.cpp`** — WDM PortCls miniport driver (`IMiniportWaveRT` + `IMiniportTopology`) exposing a 48 kHz mono 16-bit PCM capture pin fed by a spinlock-guarded 200 ms ring buffer (latency-capped at 80 ms) pumped every 10 ms via `KTIMER`/`KDPC`.
- **`inf/desklens_mic.inf`** — Root-enumerated `MEDIA` class INF registering `DeskLens Microphone` (`WAVE` + `TOPOLOGY` subdevices).
- **`installer/desklens_mic_install.cpp`** — Internal Win32 PnP root-device helper (`install <inf>` / `uninstall` / `status`, linked with `setupapi.lib` and `newdev.lib`). It is bundled directly inside the single `DeskLens_<version>_x64-setup.exe` NSIS installer (not a separate user installer) and runs silently in the background without flashing CMD windows.

## User-Mode Fallback

`desklens_vcam.dll` automatically probes `\\.\DeskLensMic` at runtime:
1. If the `DeskLens Microphone` kernel driver is installed and running, audio streams directly to `\\.\DeskLensMic` via `DeviceIoControl`.
2. If the kernel driver is not yet installed (for example, on systems without WDK/WHQL driver binaries bundled), DeskLens falls back cleanly to WASAPI virtual cables or any selected playback device.

## Prerequisites to Compile & Load `desklens_mic.sys`

1. Install **Windows Driver Kit (WDK 10/11)** matching your Windows SDK version (must include `km\portcls.h` and `wdmsec.h`).
2. Run from an elevated or developer PowerShell prompt:
   ```powershell
   .\native\windows\virtual-mic\build-driver.ps1 -Configuration Release
   ```
   This compiles `desklens_mic.sys` + `desklens_mic.cat` and copies them alongside `desklens_mic.inf` into `apps\desktop\src-tauri\resources\mic-driver\`.
3. **Driver Signing Requirement:**
   - **Development / local testing (Test Mode):** Disable UEFI Secure Boot or run `bcdedit /set testsigning on`, reboot, and sign with a local test certificate passed via `-CertThumbprint`.
   - **End-user distribution (UEFI Secure Boot enabled):** Submit the Release driver package (`.cab` / `.sys` + `.inf` + `.cat`) to the **Microsoft Hardware Dev Center (WHQL Attestation Signing)** using an EV code-signing certificate so Windows installs **"DeskLens Microphone"** silently on standard Windows 10/11 PCs.

## Manual Install / Uninstall

Once signed driver files are in place, install or remove the device as Administrator:
```powershell
.\native\windows\virtual-mic\installer\build\desklens_mic_install.exe install .\native\windows\virtual-mic\inf\desklens_mic.inf
.\native\windows\virtual-mic\installer\build\desklens_mic_install.exe status
.\native\windows\virtual-mic\installer\build\desklens_mic_install.exe uninstall
```
