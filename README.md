# DeskLens

Turn your Android phone into a low-latency Windows webcam and microphone over Wi-Fi/LAN or USB (ADB).

DeskLens pairs a lightweight Android companion app with a Windows 11 Media Foundation virtual camera driver (`DeskLens Camera`) so your phone works directly in Discord, OBS, Zoom, Microsoft Teams, and Windows Camera.

## Features

- **Native Windows 11 Virtual Camera (`DeskLens Camera`):** Implemented as an in-process COM Media Foundation source (`DeskLensVirtualCameraSource.dll`) using `MFCreateVirtualCamera` with hardware-accelerated H.264 decoding (`desklens_vcam.dll`) and zero-copy shared-memory NV12 frame delivery.
- **Wi-Fi/LAN & USB (ADB) Connectivity:** Automatic UDP discovery on port `9887`, TCP streaming on port `9886`, automatic `adb reverse` forwarding when USB debugging is enabled, and manual IP fallback.
- **Phone Microphone Streaming:** Captures 48 kHz mono 16-bit PCM audio on Android and streams directly into the standalone **DeskLens Microphone** kernel driver (`\\.\DeskLensMic`) when installed, or automatically falls back to WASAPI virtual audio cables / selectable playback devices.
- **Remote Camera Controls:** Switch resolution (`480p`, `720p`, `1080p`), frame rate (`30` / `60 FPS`), lens (`Front` / `Back`), rotation (`Auto`, `0°`, `90°`, `180°`, `270°`), mirror mode, flashlight, and microphone from either phone or PC.
- **Security & Tray Support:** Optional HMAC-SHA256 connection password protection and minimize-to-tray background operation.

## Architecture

| Component | Path | Purpose |
| --- | --- | --- |
| Wire Protocol | `crates/protocol` | Binary framing (`DLNS`), H.264 video & PCM16 audio packets, JSON control messages, HMAC auth |
| Host Core | `crates/core` | TCP/UDP discovery server, ADB USB watcher, decode pipeline, WASAPI audio host |
| Native Virtual Camera & Audio | `native/windows/virtual-camera` | `DeskLensVirtualCameraSource.dll` (MF virtual camera) & `desklens_vcam.dll` (H.264 MFT + `\\.\DeskLensMic` / WASAPI audio) |
| Native Virtual Microphone | `native/windows/virtual-mic` | Standalone WDM PortCls WaveRT kernel driver (`desklens_mic.sys`), INF, and PnP installer (`desklens_mic_install.exe`) |
| Windows Desktop App | `apps/desktop` | Tauri v2 desktop host UI and system tray integration |
| Android Mobile App | `apps/android` | Tauri v2 + native Kotlin `Camera2`/`MediaCodec` H.264 & `AudioRecord` streamer |

## Quick Start

### 1. Windows Host
1. Install **DeskLens** using `DeskLens_<version>_x64-setup.exe` (which registers `DeskLensVirtualCameraSource.dll` and opens firewall ports `9886`/`9887`) or launch the portable `DeskLens.exe` and click **Register Driver** when prompted.
2. Select **DeskLens Camera** as your camera in Discord, OBS, Zoom, or Windows Camera.

### 2. Android Phone
1. Install `DeskLens-Android.apk`.
2. Connect your phone to the same Wi-Fi/LAN as your PC (or plug in via USB with **USB Debugging** enabled).
3. Open **DeskLens**, choose your preferred resolution/FPS/rotation/microphone preset, and tap your PC from the list.

### 3. Phone Microphone Setup (Optional)

#### Standalone DeskLens Virtual Microphone vs. WASAPI Fallback
Windows 11 provides a user-mode virtual camera API (`MFCreateVirtualCamera`), which lets DeskLens create **DeskLens Camera** without a kernel driver. Creating a standalone **DeskLens Microphone** endpoint requires a kernel-mode WDM PortCls WaveRT driver (`desklens_mic.sys`), provided in [`native/windows/virtual-mic`](native/windows/virtual-mic/README.md). Because Windows Secure Boot requires EV/WHQL Microsoft Attestation signing to load kernel `.sys` drivers on end-user machines, `desklens_vcam.dll` probes `\\.\DeskLensMic` first and automatically falls back to WASAPI virtual cables when the signed kernel driver isn't installed yet.

#### Audio Specifications
- **Capture (Android):** 48 kHz, 16-bit PCM, Mono (`768 kbps`), 20 ms frames using Android `VOICE_COMMUNICATION` (with hardware acoustic echo cancellation and automatic fallback to `MIC`).
- **Playback / Driver (Windows):** Direct IOCTL streaming into `\\.\DeskLensMic` (200 ms spinlock ring buffer, 80 ms latency cap, 10 ms DPC WaveRT pump) or event-driven shared-mode WASAPI with live RMS level meter, mute toggle, and `0%–200%` gain boost.

#### Setup Steps
1. **Option A — Standalone Native Driver:** Build & sign `desklens_mic.sys` (see [`native/windows/virtual-mic/README.md`](native/windows/virtual-mic/README.md)) and install with `desklens_mic_install.exe install`. Discord, OBS, Zoom, and Windows Settings will show **DeskLens Microphone** directly with no third-party software needed.
2. **Option B — Fallback Mode (no kernel driver installed):** Install a signed virtual audio loopback such as [VB-Audio Virtual Cable](https://vb-audio.com/Cable/) (or select any output device in DeskLens).
3. Toggle **Microphone** on from either the Android app (`Mic On`) or the Windows DeskLens host (`Mic: On`).

## Building from Source

### Prerequisites
- Windows 11 (x64) with Visual Studio 2022/2026 Build Tools (MSVC + Windows SDK + CMake)
- [Rust](https://www.rust-lang.org/) & Cargo
- [Node.js](https://nodejs.org/) (`npm install` for `@tauri-apps/cli`)
- JDK 19 and Android SDK/NDK (`27.1.12297006`) for Android builds

### 1. Build Native Virtual Camera & Audio DLLs (Windows)
```powershell
. .\scripts\env-windows.ps1
cmake -S native\windows\virtual-camera -B native\windows\virtual-camera\build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build native\windows\virtual-camera\build
Copy-Item -Force native\windows\virtual-camera\build\desklens_vcam.dll apps\desktop\src-tauri\resources\desklens_vcam.dll
Copy-Item -Force native\windows\virtual-camera\build\DeskLensVirtualCameraSource.dll apps\desktop\src-tauri\resources\DeskLensVirtualCameraSource.dll
```

### 1b. Build Standalone Virtual Microphone PnP Helper & Kernel Driver (Windows)
The PnP helper (`desklens_mic_install.exe`) and `mic-driver` folder are bundled directly inside the single DeskLens Windows setup executable (`DeskLens_<version>_x64-setup.exe`), so users only run one installer:
```powershell
. .\scripts\env-windows.ps1
cmake -S native\windows\virtual-mic\installer -B native\windows\virtual-mic\installer\build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXE_LINKER_FLAGS=/MANIFEST:NO
cmake --build native\windows\virtual-mic\installer\build
Copy-Item -Force native\windows\virtual-mic\installer\build\desklens_mic_install.exe apps\desktop\src-tauri\resources\desklens_mic_install.exe
# Requires WDK 10/11 installed to compile and sign desklens_mic.sys:
.\native\windows\virtual-mic\build-driver.ps1 -Configuration Release
```

### 2. Run Rust Workspace Tests
```powershell
. .\scripts\env-windows.ps1
cargo test --workspace
```

### 3. Build Windows Desktop App & Installer
```powershell
. .\scripts\env-windows.ps1
Push-Location apps\desktop\src-tauri
npx tauri build
Pop-Location
```

### 4. Build Android APK (`arm64-v8a`)
```powershell
. .\scripts\env-windows.ps1
. .\scripts\env-android.ps1
Push-Location apps\android\src-tauri
npx tauri android build --apk --target aarch64
Pop-Location
```
