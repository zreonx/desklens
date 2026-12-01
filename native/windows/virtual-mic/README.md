# DeskLens Standalone Virtual Microphone Driver (`desklens_mic.sys`)

DeskLens provides its own standalone WDM PortCls WaveRT kernel-mode virtual microphone driver (`ROOT\DeskLensMic`) so Windows apps (Discord, OBS, Teams, Zoom, Chrome, etc.) see **"DeskLens Microphone"** directly as a native system recording device with zero third-party audio tools required.

## Architecture

- **`include/desklens_mic_ioctl.h`** — Shared kernel/user IOCTL contract (`\\.\DeskLensMic`, `IOCTL_DESKLENS_MIC_WRITE_PCM`, `IOCTL_DESKLENS_MIC_RESET`, `IOCTL_DESKLENS_MIC_GET_INFO`, `DeskLensMicDriverInfo`).
- **`src/desklens_mic.h` & `src/desklens_mic.cpp`** — WDM PortCls miniport driver (`IMiniportWaveRT` + `IMiniportTopology`) exposing a 48 kHz mono 16-bit PCM capture pin fed by a spinlock-guarded 200 ms ring buffer (latency-capped at 80 ms) pumped every 10 ms via `KTIMER`/`KDPC`.
- **`inf/desklens_mic.inf`** — Root-enumerated `MEDIA` class INF registering `DeskLens Microphone` (`Wave` + `Topology` subdevices).
- **`installer/desklens_mic_install.cpp`** — Internal Win32 PnP root-device helper (`install <inf>` / `uninstall` / `status`, linked with `setupapi.lib` and `newdev.lib`). It is bundled inside the single DeskLens setup executable (`DeskLens_<version>_x64-setup.exe`) and runs silently during install/uninstall with no flashing CMD windows.

## Building & Signing `desklens_mic.sys`

1. Install **Windows Driver Kit (WDK 11)** matching your Windows SDK version (`km\portcls.h` and `wdmsec.h`):
   ```powershell
   winget install --id Microsoft.WindowsWDK.10.0.26100.6584
   ```
2. Compile and package the driver (optionally creating `build\desklens_mic_whql.cab` for Microsoft WHQL Attestation Signing):
   ```powershell
   .\native\windows\virtual-mic\build-driver.ps1 -Configuration Release -CreateWhqlCab
   ```
   This builds `desklens_mic.sys` + `desklens_mic.cat` and copies them alongside `desklens_mic.inf` into `apps\desktop\src-tauri\resources\mic-driver\`, and packages `desklens_mic_install.exe` into `apps\desktop\src-tauri\resources\`.
3. **Driver Signing Requirement:**
   - **End-user distribution (UEFI Secure Boot enabled):** Sign `build\desklens_mic_whql.cab` with your EV code-signing certificate and submit it to the **Microsoft Hardware Dev Center (WHQL Attestation Signing)**. Extract the Microsoft-signed `.sys`, `.inf`, and `.cat` back into `apps\desktop\src-tauri\resources\mic-driver\` and rebuild DeskLens setup (`tauri build`) so **DeskLens Microphone** installs silently on any Windows 10/11 PC.
   - **Local testing only (Test Mode):** Disable Secure Boot in BIOS, run `bcdedit /set testsigning on` as Administrator, reboot, and pass `-CertThumbprint <sha1>` to `build-driver.ps1`.
