# MaxFrame

**Hardware Instant Replay, Game Recorder & Clip Studio for NVIDIA GPUs** (Windows 10 2004+ / Windows 11 x64)

MaxFrame is a native C++20, HLSL Compute Shader, and Edge WebView2 Studio application built exclusively around fixed-function **NVIDIA NVENC / NVDEC** hardware—designed for **zero in-game FPS drop**, **zero DLL injection**, **zero continuous SSD wear**, and **zero telemetry**.

---

## Highlights (v0.7.6)

- **Zero In-Game Latency & 100% Anti-Cheat Safe**
  - Zero DLL injection, zero API hooking, zero kernel drivers (safe for Easy Anti-Cheat, Riot Vanguard, BattlEye, FACEIT).
  - Pure fixed-function **NVENC 13.1 ASIC** defaults (`P5`, `HQ`, 1-Pass, `10-bit AV1 SDR`, `Competitive ROI QP-Delta`, `0%` CUDA/3D contention, `B-Frames=0`, `Lookahead=0`), zero-polling event-driven async drain, WDDM GPU Priority `0`, MMCSS `"Capture"`, and Windows 11 Hybrid-Core **EcoQoS** for background writers.
  - Direct-to-shader zero-copy **DXGI DDA** capture + unchanged-frame CFR surface reuse + Win11 **WGC** fallback; Screen Overlay HUD disabled by default so Hardware Independent Flip / G-SYNC stay undisturbed.
  - Ultra-light idle tray footprint: **~7 ms** cold start and **~13 MB** working set (WebView2 created on demand and suspended via `TrySuspend()` when minimized).
- **Zero-Wear RAM Ring Buffer (Default) + Optional SSD Disk Cache**
  - Holds compressed NVENC replay packets in RAM (`0 MB/hr` SSD writes, `< 1 ms` save snapshots) for up to 20–60 minute replay windows.
  - Optional **Single Circular SSD Ring File** (`FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_SEQUENTIAL_SCAN`, ~2 s / 4 MiB sequential `IoPriorityVeryLow` writes, `< 10 MiB` ring RAM, zero NTFS create/delete churn) for low-RAM systems or ultra-long buffers.
- **Real-Time AudioWorklet Slow-Motion Studio & Gunshot/SFX Focus**
  - Dedicated Chromium audio-thread **`AudioWorklet`** streaming 48 kHz IEEE Float32 Stereo WAV windows.
  - **Auto Cinema** speed-adaptive DSP: True-Stereo Transient-Locked WSOLA (`0.70×–2.00×`), 8-Tap Lanczos4 Windowed-Sinc (`0.46×–0.69×`), and a **Pitch-Capped Stereo Phase-Locked Vocoder** (`0.10×–0.45×`, pitch capped at `0.50×–0.58×` with 28 Hz subsonic guard, +2.5 dB @ 1.4 kHz presence bell, and quiet-clip auto-makeup).
  - **Unity ITU-R BS.775 Surround Downmix** fixes `-8.65 dB` game-audio attenuation on 7.1 headsets (SteelSeries Sonar / Razer / Logitech) + optional relative-threshold **SFX Focus** (`-5 to -10 dB`).
- **Streamlined Clip Studio & Smart Discord/Social GPU Export**
  - Big video stage on the left, **Your Clips** rail on the right, prominent Play button + direct one-click Slow-Mo strip (`0.1×–2×`), draggable visual In/Out timeline with amber highlight chapter pins, Smart-Cut frame-accurate trimming, and **100% of NVENC Pro & WASAPI Mic DSP settings** preserved cleanly under Settings.
  - **Upfront Discord Feasibility Guard** validates clip/trim duration against target size (`8 / 10 / 25 / 50 / 100 MB`) before encoding, with one-click **Auto-Select 45s** range selection and `Pass X/3` progress.
- **Broadcast-Grade Color, Audio & Container Engine**
  - Single-pass HLSL Compute Shader YUV/HDR pipeline, 4×4 Lanczos2 downscaling, BT.2390 / Mobius / Hable / Reinhard HDR10 tone mapping, CTA-861.3 live GPU MaxCLL/MaxFALL, 10-bit BT.709 SDR P010.
  - Multi-track 48 kHz WASAPI capture with QPC PI clock-drift lock (`< 2 ms` over 2 hrs), per-app Include/Exclude routing, Mic DSP Studio (80 Hz HPF, 256-pt STFT denoiser, Noise Gate, 3:1 Compressor, PTT), and AAC-LC or RFC 9639 bit-exact FLAC Lossless.
  - OBS-class **Hybrid MP4** (crash-safe fMP4 while recording → classic flat `moov` on finalize with Nero highlight chapter pins).

---

## Default Non-Swallowing Raw Input Hotkeys

| Hotkey | Action |
| :--- | :--- |
| `F10` | Save Instant Replay |
| `Alt + Shift + F10` | Enable / Disable Instant Replay |
| `Alt + F9` | Start / Stop Recording |
| `Alt + B` | Stamp Highlight Bookmark (Chapter + Keyframe) |
| `Alt + M` | Mute / Unmute Microphone |

---

## Building from Source (Windows x64)

### Prerequisites
- Visual Studio 2022 (MSVC x64 C++20 toolset) + CMake 3.24+ + Ninja
- [Microsoft.Web.WebView2](https://www.nuget.org/packages/Microsoft.Web.WebView2) extracted to `third_party/webview2`
- Static `libdav1d.a` (v1.5.1, `/MD`) built at `third_party/dav1d/dav1d-1.5.1/build_msvc/src/libdav1d.a` *(automated in `.github/workflows/release.yml`)*

### Configure, Build & Package
```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
.\packaging\build_portable.ps1 -Version 0.7.6
```

### Automated Verification Suites
```powershell
.\build\maxframe_cli.exe --test-drift
.\build\maxframe_cli.exe --test-updater
.\build\maxframe_cli.exe --test-qa --out-dir .\qa_out
.\build\MaxFrame.exe --benchmark-idle 2 --out .\bench.log
```

---

## Portable Mode

Place an empty `portable.flag` file beside `MaxFrame.exe` to store all settings in `.\Data`, clips in `.\Clips`, and temporary SSD replay cache segments in `.\Data\ReplayCache`.

> Also includes [packaging/BUILD_REPLICA_PROMPT.txt](packaging/BUILD_REPLICA_PROMPT.txt) — a complete architectural specification prompt for rebuilding MaxFrame v0.7.6.
