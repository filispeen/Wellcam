# Wellcam

Low-latency Android-to-Windows 11 virtual webcam over **USB (Android Open Accessory — AOA)** or **Wi-Fi (TCP)**.

## Overview

Wellcam consists of two applications in one repository:

- **`Server/`** — Android app (`com.filispeen.Wellcam`, Kotlin + Jetpack Compose, Camera2 + hardware `MediaCodec` H.264/H.265 encoder). Streams encoded video over USB AOA (default, no ADB or USB debugging required) or Wi-Fi TCP (port `11203`) using binary **Protocol v2**, and supports remote camera/encoder control over the `WCMD` command channel.
- **`Client/`** — Windows 11 C++17 host (**Wellcam Connect**, `wellcam_connect.exe`). Receives Protocol v2 streams over USB AOA (`libusb`) or TCP, decodes H.264/H.265 via FFmpeg (D3D11VA hardware decode with CPU fallback), rotates and letterboxes frames into a shared-memory bridge (`FrameBridge`), and exposes the **"Wellcam Connect"** virtual camera via Windows 11 Media Foundation (`MFCreateVirtualCamera` + patched `smourier/VCamSample`).

## Features

- **USB (AOA) & Wi-Fi (TCP)** transports with automatic reconnect and stream resynchronization.
- **Hardware encoding & decoding**: H.264 and H.265 (`MediaCodec` on Android, D3D11VA on Windows with automatic CPU fallback).
- **Remote phone control from PC**: switch camera, resolution, FPS, codec, CBR/VBR, auto/manual bitrate, manual shutter speed, and ISO live from `wellcam_connect`.
- **Background streaming & screen dim**: runs as an Android foreground service (`StreamService`) and dims the screen after 15 s of inactivity while keeping the stream alive.
- **Settings persistence**: phone settings and connection method are persisted across restarts.

## Quick Start

### 1. Android Server (`Server/`)

Build and install the debug APK with Gradle (requires JDK 17+ and Android SDK):

```bash
cd Server
./gradlew assembleDebug
```

Or open `Server/` in Android Studio and run on a Camera2-capable Android 8.0+ (API 26+) device.

### 2. Windows 11 Client (`Client/`)

See [`Client/README.md`](Client/README.md) for full prerequisites (Visual Studio 2022/2026, Windows SDK 10.0.22000+, `vcpkg`, and WinUSB setup via Zadig for AOA):

```powershell
# Build and register the virtual camera Media Foundation COM DLL (once)
cd Client
Set-ExecutionPolicy -Scope Process Bypass
.\install.ps1
# Copy built DLLs to a system-readable folder (e.g. C:\ProgramData\CppVirtualCamera\) and run elevated:
regsvr32 VCamSampleSource.dll

# Build wellcam_connect.exe
cmake --preset default
cmake --build --preset release

# Run from an elevated terminal (USB AOA default, or --tcp <phone-ip>:11203 for Wi-Fi)
.\build\Release\wellcam_connect.exe
```

## Documentation

- [`Client/README.md`](Client/README.md) — Windows virtual camera setup, vcpkg/CMake build, CLI options, and remote commands.
- [`Server/docs/AOA_PROTOCOL.md`](Server/docs/AOA_PROTOCOL.md) — Wire specification for USB AOA handshake, Protocol v2 framing, and the `WCMD` command/state channel.
- [`PLAN.md`](PLAN.md) — Development roadmap and current stage tracking.
- [`AGENTS.md`](AGENTS.md) — Architecture map and engineering invariants for contributors and coding agents.

## License

Apache License 2.0 — see [`LICENSE`](LICENSE).
