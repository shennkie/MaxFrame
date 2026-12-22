param(
    [string]$Version = "0.7.0",
    [string]$BuildDir = "$PSScriptRoot\..\build",
    [string]$DistDir  = "$PSScriptRoot\..\dist"
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$cleanVer = $Version.TrimStart('v', 'V')

New-Item -ItemType Directory -Force -Path $DistDir | Out-Null
$stage = Join-Path $DistDir "MaxFrame-v$cleanVer-win-x64"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path $stage | Out-Null

$guiExe = Join-Path $BuildDir 'MaxFrame.exe'
$cliExe = Join-Path $BuildDir 'maxframe_cli.exe'
if (-not (Test-Path $guiExe)) { throw "Missing $guiExe" }
if (-not (Test-Path $cliExe)) { throw "Missing $cliExe" }

$toolsDir = Join-Path $stage 'tools'
New-Item -ItemType Directory -Force -Path $toolsDir | Out-Null
Copy-Item $guiExe -Destination $stage
Copy-Item $cliExe -Destination $toolsDir
$replicaPrompt = Join-Path $PSScriptRoot 'BUILD_REPLICA_PROMPT.txt'
if (Test-Path $replicaPrompt) {
    Copy-Item $replicaPrompt -Destination $stage
}
Set-Content -Path (Join-Path $stage 'portable.flag') -Value 'portable' -Encoding ASCII
@"
MaxFrame v$cleanVer — Hardware Instant Replay & Clip Studio for NVIDIA GPUs (Windows 10 2004+ / 11 x64)
========================================================================================================
Requirements:
- NVIDIA GeForce GPU (RTX 20 / 30 / 40 / 50 series) with up-to-date Game Ready / Studio driver.
- Zero telemetry, zero accounts, zero DLL injection (100% EAC/Vanguard/BattlEye-safe), zero external FFmpeg.

Portable Mode:
- Because portable.flag is present, settings live in .\Data and recordings in .\Clips.

Usage:
- Launch MaxFrame.exe for the tray + WebView2 Studio UI.
- Launch MaxFrame.exe --minimized to start straight in the system tray.
- Advanced CLI / benchmark / QA utility is located in .\tools\maxframe_cli.exe.

Key Features (v0.7.0 MaxFrame Rebrand, Streamlined Studio UX & Smart Discord Export Guard):
- MaxFrame Brand & Multi-Resolution Icon Suite: custom obsidian-carbon + electric-lime twin-blade M emblem embedded across Desktop/Explorer (.ico 16-256px), Window Titlebar mini-icon, Taskbar, System Tray status states (Idle / Cyan Replay / Red Record), and Studio SVG header.
- Streamlined Studio UX (100% of Features & Settings Preserved): big video stage on the left, calm Your Clips rail on the right, prominent Play button + direct one-click Slow-Mo speed strip (0.1x-2x + SFX Focus + Tune popover), contextual Trim & Discord/Share drawers, single-bar consolidated capture controls (Replay ON, split Save Clip F10 menu, Record), clickable live telemetry/target pill, and clean Simple + expandable Advanced NVENC Pro settings.
- Upfront Discord / Social Export Feasibility Guard: validates clip/range duration against target file size (8/10/25/50/100 MB) BEFORE encoding both in the live UI banner (with one-click Auto-Select 45s helper) and inside C++ ExportForDiscord(), eliminating wasted multi-pass loops and reporting exact Pass X/3 progress.
- Zero-Flicker OLED / 240Hz G-SYNC / RTX 50-Series Stability: disables Chromium DirectComposition MPO overlays in WebView2, eliminates hidden VU CSS animation bursts, skips redundant Studio DOM repaints (1 Hz telemetry), stops failed-window WGC lock retry loops, prefers native DuplicateOutput on SDR monitors, and recovers transient DXGI_ERROR_ACCESS_LOST in-place.
- Real-Time AudioWorklet Slow-Motion Studio Engine: Auto Cinema speed-adaptive DSP (WSOLA 0.70x-2.00x, 8-Tap Lanczos4 0.42x-0.69x, Bullet-Time 4-Voice Polyphonic One-Shot SFX Engine 0.10x-0.41x) + Look-Ahead Zero-Phase Gunshot/SFX Focus + Rate-PLL + 48 kHz Float32 WAV streaming.
- Pure Fixed-Function NVENC ASIC defaults (1-Pass, 0% CUDA/3D contention, WDDM Priority 0 + MMCSS Capture + Win11 EcoQoS), Zero-Latency DXGI DDA, Screen Overlay HUD OFF by default, Frame-Accurate A/V Sync across FPS swings, Choice of Zero-Wear RAM Ring Buffer (default) or Optional Coalesced SSD Disk Cache, OBS-Class Hybrid MP4, VRR/G-SYNC VFR, FLAC Lossless, and 256-pt STFT Mic Denoiser.
- Includes BUILD_REPLICA_PROMPT.txt: complete AI architecture prompt to rebuild an exact replica of MaxFrame v$cleanVer.

Default Non-Swallowing Raw Input Hotkeys:
- F10          : Save Instant Replay
- Alt+Shift+F10: Enable / Disable Instant Replay
- Alt+F9       : Start / Stop Recording
- Alt+B        : Stamp Highlight Bookmark (Chapter + Keyframe)
- Alt+M        : Mute / Unmute Microphone
"@ | Set-Content -Path (Join-Path $stage 'README.txt') -Encoding UTF8

$zipPath = Join-Path $DistDir "MaxFrame-v$cleanVer-win-x64-portable.zip"
if (Test-Path $zipPath) { Remove-Item $zipPath -Force }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory($stage, $zipPath, [System.IO.Compression.CompressionLevel]::Optimal, $false)
Remove-Item $stage -Recurse -Force

$zipSize = (Get-Item $zipPath).Length
if ($zipSize -ge 10485760) {
    throw "Portable ZIP exceeds 10 MB budget: $zipSize bytes"
}

$hash = (Get-FileHash -Path $zipPath -Algorithm SHA256).Hash.ToLower()
$guiHash = (Get-FileHash -Path $guiExe -Algorithm SHA256).Hash.ToLower()
$cliHash = (Get-FileHash -Path $cliExe -Algorithm SHA256).Hash.ToLower()

@(
    "$hash  MaxFrame-v$cleanVer-win-x64-portable.zip"
    "$guiHash  MaxFrame.exe"
    "$cliHash  maxframe_cli.exe"
) | Set-Content -Path (Join-Path $DistDir 'SHA256SUMS.txt') -Encoding ASCII

Write-Output ("Portable ZIP: {0} ({1} bytes / {2:F3} MB)" -f $zipPath, $zipSize, ($zipSize / 1048576.0))
Write-Output ("SHA-256     : {0}" -f $hash)
