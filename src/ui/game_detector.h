#pragma once

#include <windows.h>

#include <string>

namespace zerocap {

struct DetectedGame {
    bool isGame = false;
    DWORD pid = 0;
    HWND hwnd = nullptr;
    std::wstring exeName;
    std::wstring displayTitle; // Human-readable (e.g. "Apex Legends")
    std::wstring title;        // Filename-safe sanitized (e.g. "Apex_Legends")
};

// Returns true if exeName matches a known popular PC game executable (case-insensitive).
bool IsKnownGameExe(const std::wstring& exeName);

// Lightweight foreground fullscreen/borderless game detector (zero DLL injection).
// Detects games covering a monitor's full bounds and excludes Windows shell/browsers/editors.
DetectedGame DetectForegroundGame();

// Detects the active game window even when Alt-Tabbed out (prefers known game EXEs,
// then monitor-covering non-ignored windows). Zero DLL injection — 100% EAC-safe.
DetectedGame DetectActiveGame();

// Finds the largest visible non-minimized top-level window matching exeName (case-insensitive).
DetectedGame FindWindowByExe(const std::wstring& exeName);

// Enforces clip directory storage quota (deletes oldest non-favorite .mp4 files when exceeded).
uint32_t EnforceClipsStorageQuota(const std::wstring& clipsDir, double maxGb);

} // namespace zerocap
