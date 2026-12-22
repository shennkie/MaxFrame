#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>

namespace zerocap {

struct HotkeyBinding {
    uint32_t vk = 0;         // Virtual key (or VK_XBUTTON1 / VK_XBUTTON2 for mouse side buttons)
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool enabled = true;

    std::wstring ToDisplayString() const;
};

struct HotkeyConfig {
    HotkeyBinding toggleRecord{VK_F9, false, true, false, true};       // Alt+F9
    HotkeyBinding toggleReplay{VK_F10, false, true, true, true};       // Alt+Shift+F10
    HotkeyBinding saveReplay{VK_F10, false, false, false, true};       // F10
    HotkeyBinding bookmark{ 'B', false, true, false, true};            // Alt+B
    HotkeyBinding muteMic{ 'M', false, true, false, true};             // Alt+M
    HotkeyBinding pushToTalk{0, false, false, false, false};           // Optional
};

enum class HotkeyAction {
    ToggleRecord,
    ToggleReplay,
    SaveReplay,
    Bookmark,
    MuteMic
};

// Non-swallowing global Raw Input hotkey listener (WM_INPUT + RIDEV_INPUTSINK).
// - NEVER steals keystrokes from games or apps (fixes F9 hijack!)
// - Uses live GetAsyncKeyState modifier queries (eliminates stuck Alt/Ctrl/Shift after Alt+Tab)
// - Suppresses OS auto-repeat while a key is held down
// - Supports keyboard combos AND mouse side buttons (XBUTTON1/XBUTTON2)
class HotkeyManager {
public:
    using ActionCallback = std::function<void(HotkeyAction)>;
    using PttCallback = std::function<void(bool pressed)>;

    bool Register(HWND hwnd, const HotkeyConfig& config, ActionCallback onAction, PttCallback onPtt = nullptr);
    void UpdateConfig(const HotkeyConfig& config);
    HotkeyConfig GetConfig() const { return m_config; }

    // Call from WndProc on WM_INPUT.
    void HandleRawInput(HRAWINPUT hRaw);

    // Core dispatch entry point (also directly unit-testable without hardware input).
    void ProcessKeyEvent(uint32_t vk, bool isDown, bool ctrl, bool alt, bool shift);

private:
    bool Matches(const HotkeyBinding& b, uint32_t vk, bool ctrl, bool alt, bool shift) const;
    bool NeedsMouseRawInput() const;
    void SyncMouseRegistration();

    HWND m_hwnd = nullptr;
    bool m_mouseRegistered = false;
    HotkeyConfig m_config{};
    ActionCallback m_onAction;
    PttCallback m_onPtt;
    bool m_keyDown[256]{};
    ULONGLONG m_keyDownTick[256]{};
    bool m_pttDown = false;
};

} // namespace zerocap
