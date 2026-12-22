#pragma once

#include <windows.h>

#include <string>

namespace zerocap {

enum class HudMode {
    Hidden,
    Replay,
    Recording,
    Both
};

// Lightweight non-injected Win32 click-through status pill & transient toast.
// Excluded from recordings via SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE).
// Zero DLL injection — 100% safe for Vanguard, EAC, BattlEye, Ricochet, and FACEIT.
class OverlayHud {
public:
    OverlayHud() = default;
    ~OverlayHud();

    OverlayHud(const OverlayHud&) = delete;
    OverlayHud& operator=(const OverlayHud&) = delete;

    bool Initialize(HINSTANCE hInst);
    void Shutdown();

    void SetEnabled(bool enabled);
    bool IsEnabled() const { return m_enabled; }
    void SetStatus(HudMode mode, bool micMuted);
    void SetReplayTimer(double bufferedSec, double windowSec);
    void SetTargetName(const std::wstring& name);
    void ShowToast(const std::wstring& text, DWORD durationMs = 2400);

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool EnsureWindow();
    void DestroyHudWindow();
    void EnsureGdiplus();
    void Repaint();

    HINSTANCE m_hInst = nullptr;
    bool m_classRegistered = false;
    ULONG_PTR m_gdiplusToken = 0;
    bool m_gdiplusStarted = false;
    HWND m_hwnd = nullptr;
    bool m_enabled = false;
    HudMode m_mode = HudMode::Hidden;
    bool m_micMuted = false;
    double m_bufSec = 0.0;
    double m_winSec = 1200.0;
    std::wstring m_targetName;
    std::wstring m_toastText;
    ULONGLONG m_toastUntil = 0;
    std::wstring m_lastRenderedLabel;
    HudMode m_lastRenderedMode = HudMode::Hidden;
};

} // namespace zerocap
