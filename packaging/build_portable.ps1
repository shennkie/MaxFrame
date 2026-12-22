param(
    [string]$Version = "0.7.6",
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

Key Features (v0.7.6 Sony Sound Engineer Slow-Mo Overhaul & +8.65 dB 7.1 Surround Downmix Fix):
- Pitch-Capped Hybrid Cinema Slow-Motion Engine: replaced deep unpitched varispeed (-2 to -3.3 octaves) & breath-boosting EQ with a 2048-pt Laroche-Dolson Identity Phase-Locked Stereo Phase Vocoder + 8-tap Lanczos4 capped at 0.50x..0.58x pitch for 0.10x..0.45x — preserving full weighty game audio (footsteps, voices, gunshots, ambience) with 0 stereo collapse!
- Clean Speed-Adaptive EQ & Quiet-Clip Auto-Makeup: 28 Hz subsonic guard + warm +2.5 dB @ 1400 Hz presence bell (removed 240 Hz scoop & 2.4 kHz breath shelf) + Fletcher-Munson pitch recovery & peak-guarded quiet-clip boost (+10 to +21 dBA louder on existing quiet clips!) + relative-threshold gentle optional SFX Focus (-5 to -10 dB).
- +8.65 dB 7.1 / +6.88 dB 5.1 Surround Downmix Fix: ITU-R BS.775 unity front-channel downmix protected by C1 softCeil(0.92) fixes SteelSeries Sonar & surround headset game audio being crushed -8.65 dB below mic level!
- Includes v0.7.5 Direct-to-Shader Zero-Copy DDA Capture, CFR Unchanged-Frame Reuse, Free-Quality Pure-ASIC P5/10-bit/ROI Defaults, Event-Driven NVENC Drain, and Zero-Churn Single Circular SSD Ring File.
- Isolated System Audio Loopback + Output Device Picker (fixes SteelSeries Sonar virtual mic render-endpoint bleed), Record Microphone & Start with Windows Default ON, Silent Tray Startup Alert (zero screen overlays), In-App PTT Indicator, Game-Only Instant Replay (Default) + Desktop Capture Toggle, MaxFrame Brand & Icon Suite, Streamlined Studio UX, Upfront Discord Feasibility Guard, Real-Time AudioWorklet Slow-Mo SFX Engine, Zero-Wear RAM Ring Buffer (default) + Optional SSD Disk Cache, OBS-Class Hybrid MP4, VRR/G-SYNC VFR, FLAC Lossless, and 256-pt STFT Mic Denoiser.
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
