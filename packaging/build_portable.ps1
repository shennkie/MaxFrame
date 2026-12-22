param(
    [string]$Version = "0.7.1",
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

Key Features (v0.7.1 Auto-Start Fix, Game-Only Replay Mode & Complete Settings Audit):
- Windows Auto-Start Fix: Start with Windows (HKCU\...\Run\MaxFrame) now works in both Portable and Installed modes and re-syncs automatically on launch when moved or upgraded.
- Game-Only Instant Replay (Default) + Desktop Capture Toggle: new Game Only / Desktop: ON toggle right next to Instant Replay. In Game Only mode, Replay arms and stays idle (0% GPU/CPU capture) until a game launches, auto-starts when a game is detected, and pauses back to Armed ~3s after the game closes.
- Complete Settings Audit & Live Hot-Apply: fixed Record Microphone recording when unchecked (hard-mutes live + cleanly drops/adds Microphone track), fixed audio track topology (no forced SystemLoopback when muted, no double-volume leak with Include/Exclude app filters), added real Push-to-Talk key picker (V, Caps Lock, Left Alt, Tilde, Mouse 4/5) with Raw Input modifier support, live-updated cursor/highlight/reset/chimes/quota, auto-restarted Replay on structural changes, and guarded early UI saves against overwriting monitor/mic/app selections.
- MaxFrame Brand & Multi-Resolution Icon Suite, Streamlined Studio UX (100% of Features & Settings Preserved), Upfront Discord Feasibility Guard, Zero-Flicker OLED/240Hz Stability, Real-Time AudioWorklet Slow-Mo SFX Engine, Zero-Wear RAM Ring Buffer (default) + Optional SSD Disk Cache, OBS-Class Hybrid MP4, VRR/G-SYNC VFR, FLAC Lossless, and 256-pt STFT Mic Denoiser.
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
