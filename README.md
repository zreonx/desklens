# DeskLens

Turn your Android phone into a low-latency Windows webcam and microphone over Wi-Fi/LAN or USB (ADB).

DeskLens pairs a lightweight Android companion app with a Windows 11 Media Foundation virtual camera driver (`DeskLens Camera`) so your phone works directly in Discord, OBS, Zoom, Microsoft Teams, and Windows Camera.

## Features

- **Native Windows 11 Virtual Camera (`DeskLens Camera`):** Implemented as an in-process COM Media Foundation source (`DeskLensVirtualCameraSource.dll`) using `MFCreateVirtualCamera` with hardware-accelerated H.264 decoding (`desklens_vcam.dll`) and zero-copy shared-memory NV12 frame delivery.
- **Wi-Fi/LAN & USB (ADB) Connectivity:** Automatic UDP discovery on port `9887`, TCP streaming on port `9886`, automatic `adb reverse` forwarding when USB debugging is enabled, and manual IP fallback.
- **Phone Microphone Streaming:** Captures 48 kHz mono 16-bit PCM audio on Android and renders via low-latency event-driven WASAPI on Windows—automatically routing into **VB-Audio Virtual Cable** (`CABLE Input` → `CABLE Output`) or any selectable Windows playback device.
- **Remote Camera Controls:** Switch resolution (`480p`, `720p`, `1080p`), frame rate (`30` / `60 FPS`), lens (`Front` / `Back`), rotation (`Auto`, `0°`, `90°`, `180°`, `270°`), mirror mode, flashlight, and microphone from either phone or PC.
- **Security & Tray Support:** Optional HMAC-SHA256 connection password protection and minimize-to-tray background operation.

## Architecture

| Component | Path | Purpose |
| --- | --- | --- |
| Wire Protocol | `crates/protocol` | Binary framing (`DLNS`), H.264 video & PCM16 audio packets, JSON control messages, HMAC auth |
| Host Core | `crates/core` | TCP/UDP discovery server, ADB USB watcher, decode pipeline, WASAPI audio host |
| Native Windows Driver | `native/windows/virtual-camera` | `DeskLensVirtualCameraSource.dll` (MF virtual camera) & `desklens_vcam.dll` (H.264 MFT + WASAPI audio) |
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
1. Install [VB-Audio Virtual Cable](https://vb-audio.com/Cable/) on Windows so **CABLE Input (VB-Audio Virtual Cable)** is available.
2. Toggle **Microphone** on from either the Android app or the Windows DeskLens host.
3. DeskLens automatically routes phone audio to the Virtual Audio Cable (or any playback device you select). In Discord/OBS/Zoom, select **CABLE Output (VB-Audio Virtual Cable)** as your microphone input.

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
