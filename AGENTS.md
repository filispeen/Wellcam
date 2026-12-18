# AGENTS.md — Wellcam

Guidance for AI coding agents working in the **Wellcam** monorepo.

## 1. Project Overview

Wellcam turns an Android phone into a low-latency Windows 11 virtual webcam over **USB (Android Open Accessory — AOA, default)** or **Wi-Fi (TCP)**.

- **`Server/`** — Android app (`com.filispeen.Wellcam`, Kotlin + Jetpack Compose, `minSdk 26`, `compileSdk`/`targetSdk 37`). Captures camera frames via Camera2, encodes H.264 / H.265 with hardware `MediaCodec`, and streams over AOA or TCP using binary **Protocol v2**.
- **`Client/`** — Windows 11 C++17 host (`wellcam_connect.exe`, CMake + vcpkg: FFmpeg `avcodec`/`swscale`, `libusb`, `nlohmann-json`). Receives Protocol v2 streams, decodes via D3D11VA (GPU) with CPU fallback, rotates/letterboxes frames into a fixed-size BGRA shared-memory buffer (`FrameBridge`), and registers the Windows 11 Media Foundation virtual camera `"Wellcam Connect"` backed by a patched `smourier/VCamSample` COM DLL (`VCamSampleSource.dll`).
- **License**: Apache-2.0 (`LICENSE`).

## 2. Repository Map

### Server (`Server/app/src/main/java/com/filispeen/Wellcam/`)
- `MainActivity.kt` — Single-activity entry point (`singleTop`); forwards `USB_ACCESSORY_ATTACHED` intents via `viewModel.refreshAccessory()`.
- `ServerViewModel.kt` — Central state, `SharedPreferences("wellcam_settings")` persistence, `EncoderSpec` lifecycle, orientation tracking, and `WCMD` command dispatch / JSON state serialization.
- `CameraServerLandscape.kt` — Adaptive landscape/portrait Compose UI (preview, zoom bar, `General` / `Camera` tabs, `AdvancedDialog`, `RotatePrompt`, status badge).
- `StreamService.kt` — Foreground service (`FOREGROUND_SERVICE_CAMERA`) holding `PARTIAL_WAKE_LOCK` during streaming.
- `ScreenDim.kt` — Keeps screen on while streaming and dims brightness to `0.02f` after 15 s idle.
- `camera/`:
  - `CameraBackend.kt` — Backend interface, `CameraConfig`, `ExposureLimits`, `CameraBackends.create()`, preview transform math.
  - `Camera2Backend.kt` — Primary streaming backend (Camera2 `TEMPLATE_RECORD` / `TEMPLATE_PREVIEW`, zoom via `CONTROL_ZOOM_RATIO` or crop region, live manual shutter/ISO, AF continuous video).
  - `Camera1Backend.kt` — Legacy fallback for preview only (streaming requires Camera2).
  - `CameraPreview.kt` — Compose `TextureView` host; supports headless keep-alive streaming when preview surface is destroyed.
  - `CameraCapabilities.kt` — Aspect-ratio grouping and default size/FPS selection.
- `encoder/`:
  - `VideoEncoder.kt` — Hardware `MediaCodec` surface encoder (`COLOR_FormatSurface`, 1 s I-frame interval, CBR/VBR, `requestSync()`, capability checks).
  - `EncoderSupport.kt` — Codec discovery, size/bitrate validation, auto-bitrate calculation (`0.20` bpp H.264, `0.14` bpp H.265).
- `transport/`:
  - `VideoTransport.kt` — `VideoTransport`, `ClientListener`, `ServerState`.
  - `Protocol.kt` — Protocol v2 wire framing (`WCAM` header + typed packets).
  - `CommandParser.kt` — Streaming parser for client `WCMD` commands and non-`WCMD` `HELO` triggers.
  - `VideoStreamer.kt` — Bridges `VideoEncoder` and `VideoTransport`, handles intro (`header` + `config` + `state`), congestion dropping (`BacklogLimit = 2 MB`) with keyframe recovery, and opt-in state publishing.
  - `AoaTransport.kt` — USB Accessory transport (`Filispeen` / `Wellcam`, legacy `WinCam`), permission flow, 16 KB write slices, 3 s write-stall / 8 MB queue abort without closing accessory.
  - `TcpServer.kt` — Single-client TCP server on port `11203` (`tcpNoDelay = true`, 3 s stall / 8 MB queue abort).
  - `LocalAddresses.kt` — Local IPv4 discovery for Wi-Fi display.
- `Server/docs/AOA_PROTOCOL.md` — Authoritative specification of AOA handshake, Protocol v2, and Command Channel (section 9).
- `Server/docs/aoa_test.py` — Standalone Python (`pyusb`) diagnostic script for AOA streaming.

### Client (`Client/`)
- `src/main.cpp` — CLI arg parsing, elevated `FrameBridge::Writer` + `VirtualCamera` startup, reconnect loop, stdin command thread, stats logging.
- `src/protocol.h` / `src/protocol.cpp` — Protocol v2 `StreamParser` (resyncs on `WCAM\x02{1|2}` anywhere in stream) and `BuildCommand()` (`WCMD`).
- `src/transport.h`, `src/aoa_transport.cpp`, `src/tcp_transport.cpp` — `Transport` abstraction; AOA via `libusb` (supports `0x18D1:0x2D00` and `0x2D01`, interface with bulk IN+OUT, `HELO` resync) and Winsock2 non-blocking TCP.
- `src/control.h` / `src/control.cpp` — Console remote-control parser (`state`, `show`, `camera`, `resolution`, `fps`, `codec`, `cbr`, `bitrate`, `shutter`, `iso`, `r`, `q`) and JSON state cache.
- `src/decoder.h` / `src/decoder.cpp` — FFmpeg low-delay H.264/H.265 decoder (`AV_HWDEVICE_TYPE_D3D11VA` with CPU fallback).
- `src/renderer.h` / `src/renderer.cpp` — `sws_scale` colorspace/scaling to BGRA, 0/90/180/270° tiled rotation, letterboxing into fixed output size (`1920x1080` default or `--size WxH`).
- `src/vcam.h` / `src/vcam.cpp` — Windows 11 `MFCreateVirtualCamera` lifecycle wrapper (`CLSID` `{3cad447d-f283-4af4-a3b2-6f5363309f52}`).
- `bridge/FrameBridge.h` — Header-only shared-memory seqlock (`Global\CppVirtualCamera.Frame`, max `3840x2160` BGRA) shared between `wellcam_connect.exe` and `VCamSampleSource.dll`.
- `patches/vcam-bridge.patch` + `install.ps1` — Clones `smourier/VCamSample` into `Client/upstream/`, copies `FrameBridge.h`, patches `VCamSampleSource` to read from `FrameBridge` (advertising NV12 + RGB32 at 30 fps), and builds x64 Release.
- `tools/FrameSender.cpp` — Optional standalone Media Foundation test sender for `FrameBridge`.

## 3. Build & Run Commands

### Android Server (`Server/`)
```bash
cd Server
./gradlew assembleDebug        # Build debug APK
./gradlew testDebugUnitTest    # Run JVM unit tests
```
- Requires JDK 17+ / Android SDK 37 (see `Server/gradle/libs.versions.toml` and `Server/app/build.gradle.kts`).

### Windows Client (`Client/`)
Prerequisites: Windows 11 (22000+), Visual Studio 2022 (`v143` toolset) or VS 2026 (`v145`), Windows SDK 10.0.22000+, `VCPKG_ROOT` set.
```powershell
# 1. Build and register the Media Foundation COM source DLL (once, or after FrameBridge/patch changes)
cd Client
Set-ExecutionPolicy -Scope Process Bypass
.\install.ps1                  # or -Toolset v145 / -SkipBuild
# Copy built DLLs to a system-readable path (e.g. C:\ProgramData\CppVirtualCamera\) and run elevated:
regsvr32 VCamSampleSource.dll

# 2. Build wellcam_connect.exe
cmake --preset default
cmake --build --preset release

# 3. Run (elevated terminal required for Global\ shared memory)
.\build\Release\wellcam_connect.exe
.\build\Release\wellcam_connect.exe --tcp <phone-ip>:11203
```

## 4. Protocol & Cross-Component Invariants

Changes to wire formats, accessory strings, or command schemas **must** be updated in lockstep across:
1. `Server/docs/AOA_PROTOCOL.md` (source of truth)
2. `Server/app/src/main/java/com/filispeen/Wellcam/transport/Protocol.kt`, `CommandParser.kt`, `AoaTransport.kt`, `ServerViewModel.kt`
3. `Client/src/protocol.h`, `protocol.cpp`, `aoa_transport.cpp`, `control.h`, `control.cpp`

Key invariants:
- **Stream Header (14 B, big-endian)**: `WCAM` (4) | `version=2` (u8) | `codec` (`1`=H.264, `2`=H.265) | `width` (u16) | `height` (u16) | `fps` (u16) | `rotation` (u16, `sensorOrientation`).
- **Stream Packet (14 B header + payload, big-endian)**: `type` (`0`=Config, `1`=Frame, `2`=State) | `flags` (bit 0 = keyframe, bits 1–2 = phone orientation quarter `0..3`) | `pts` (u64 µs) | `size` (u32, max 16 MB on client) | `payload`.
- **Command Frame (`WCMD`, Client → Server, big-endian)**: `WCMD` (4) | `type` (`1`=StateRequest, `2`=Set) | `length` (u16) | UTF-8 JSON.
- **State Opt-In**: Server only emits `TYPE_STATE` packets after receiving at least one `WCMD` in the current connection; opt-in resets on disconnect.
- **Mid-Stream Restart**: Changing `camera`, `codec`, `resolution`, `fps`, `bitrate`, or `constantBitrate` restarts camera + encoder and injects a new `WCAM` header + config + keyframe mid-stream. `StreamParser` must detect `WCAM\x02{1|2}` at packet boundaries and re-open the decoder.
- **AOA Strings**: `manufacturer="Filispeen"`, `model="Wellcam"` (server also accepts legacy `"WinCam"` in `AoaTransport.kt` and `res/xml/accessory_filter.xml`), `version="1"`.
- **AOA Bulk Reads**: Read buffer must be a multiple of 512 bytes; on `LIBUSB_ERROR_TIMEOUT`, still process `transferred > 0` bytes. Any non-`WCMD` bytes on bulk OUT trigger `HELO` resync on the phone.

## 5. Critical Engineering Guardrails

- **Never pass a released `MediaCodec` surface to Camera2**: In `ServerViewModel.kt`, `surfaceFor(encoderSpec)` gates `encoderSurface` by matching `surfaceSpec` so Compose recomposition never hands a stale/released `Surface` to `Camera2Backend` during settings changes. Preserve this invariant.
- **Fixed Virtual Camera Output Size**: `FrameBridge::Writer::Announce(w, h)` must run **before** `VirtualCamera::Start()`. `Renderer` must always letterbox into `(lockedWidth_, lockedHeight_)` so phone rotation or resolution changes never mismatch `VCamSampleSource.dll`'s negotiated media type (mismatch produces black frames).
- **Virtual Camera Patch Hygiene**: Never commit `Client/upstream/`. Changes to the virtual camera COM source must go into `Client/patches/vcam-bridge.patch` (and `Client/bridge/FrameBridge.h`) and remain cleanly applicable via `install.ps1`.
- **No Unintended Remote Control Surface**: Connection method, address, and Start/Stop remain phone-side only unless explicitly changed in `PLAN.md` and `AOA_PROTOCOL.md`.
- **Keep `Server` Camera2-safe on background**: `CameraPreview.kt` supports headless streaming when `TextureView` is destroyed while `encoderSurface != null`; do not break background/screen-off streaming.

## 6. Verification & Workflow

- Before modifying protocol or state fields, verify both Server and Client handling and update `Server/docs/AOA_PROTOCOL.md`.
- When editing pure logic (`Protocol`, `CommandParser`, `StreamParser`, `Controller`, `EncoderSupport`, `CameraCapabilities`), add or update unit tests alongside changes.
- Note that this Linux sandbox cannot compile Windows MSVC/Media Foundation binaries (`Client/`) or run Android instrumentation tests; verify syntax/logic carefully and keep patches clean for local Windows/Android builds.
