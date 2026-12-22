#include "ui/hotkey_manager.h"

#include <sstream>
#include <vector>

namespace zerocap {

std::wstring HotkeyBinding::ToDisplayString() const {
    if (!enabled || vk == 0) return L"Unbound";
    std::wstring s;
    if (ctrl) s += L"Ctrl+";
    if (alt) s += L"Alt+";
    if (shift) s += L"Shift+";
    if (vk == VK_XBUTTON1) s += L"Mouse4";
    else if (vk == VK_XBUTTON2) s += L"Mouse5";
    else if (vk >= VK_F1 && vk <= VK_F24) s += L"F" + std::to_wstring(vk - VK_F1 + 1);
    else if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) s.push_back(static_cast<wchar_t>(vk));
    else {
        wchar_t name[64]{};
        UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        if (sc && GetKeyNameTextW(static_cast<LONG>(sc << 16), name, 64) > 0) s += name;
        else s += L"VK" + std::to_wstring(vk);
    }
    return s;
}

bool HotkeyManager::NeedsMouseRawInput() const {
    auto isMouseBind = [](const HotkeyBinding& b) {
        return b.enabled && (b.vk == VK_XBUTTON1 || b.vk == VK_XBUTTON2);
    };
    return isMouseBind(m_config.toggleRecord) ||
           isMouseBind(m_config.toggleReplay) ||
           isMouseBind(m_config.saveReplay) ||
           isMouseBind(m_config.bookmark) ||
           isMouseBind(m_config.muteMic) ||
           isMouseBind(m_config.pushToTalk);
}

void HotkeyManager::SyncMouseRegistration() {
    if (!m_hwnd) return;
    const bool needMouse = NeedsMouseRawInput();
    if (needMouse == m_mouseRegistered) return;

    RAWINPUTDEVICE ridMouse{};
    ridMouse.usUsagePage = 0x01;
    ridMouse.usUsage = 0x02;
    if (needMouse) {
        ridMouse.dwFlags = RIDEV_INPUTSINK;
        ridMouse.hwndTarget = m_hwnd;
    } else {
        ridMouse.dwFlags = RIDEV_REMOVE;
        ridMouse.hwndTarget = nullptr;
    }
    if (RegisterRawInputDevices(&ridMouse, 1, sizeof(RAWINPUTDEVICE))) {
        m_mouseRegistered = needMouse;
    }
}

bool HotkeyManager::Register(HWND hwnd, const HotkeyConfig& config, ActionCallback onAction, PttCallback onPtt) {
    m_hwnd = hwnd;
    m_config = config;
    m_onAction = std::move(onAction);
    m_onPtt = std::move(onPtt);
    std::fill_n(m_keyDown, 256, false);
    std::fill_n(m_keyDownTick, 256, 0ULL);
    m_pttDown = false;
    m_mouseRegistered = false;

    if (!hwnd) return false;

    // Register Keyboard Raw Input only by default.
    // NEVER register global Mouse RIDEV_INPUTSINK unless a mouse button (XBUTTON1/XBUTTON2) is actually bound —
    // 1000-8000 Hz gaming mice otherwise flood WM_INPUT thousands of times/sec and stutter FPS games!
    RAWINPUTDEVICE ridKb{};
    ridKb.usUsagePage = 0x01;
    ridKb.usUsage = 0x06;
    ridKb.dwFlags = RIDEV_INPUTSINK;
    ridKb.hwndTarget = hwnd;

    const bool ok = RegisterRawInputDevices(&ridKb, 1, sizeof(RAWINPUTDEVICE)) != FALSE;
    SyncMouseRegistration();
    return ok;
}

void HotkeyManager::UpdateConfig(const HotkeyConfig& config) {
    m_config = config;
    SyncMouseRegistration();
}

bool HotkeyManager::Matches(const HotkeyBinding& b, uint32_t vk, bool ctrl, bool alt, bool shift) const {
    return b.enabled && b.vk != 0 && b.vk == vk &&
           b.ctrl == ctrl && b.alt == alt && b.shift == shift;
}

void HotkeyManager::ProcessKeyEvent(uint32_t vk, bool isDown, bool ctrl, bool alt, bool shift) {
    if (vk == 0 || vk == 0xFF) return;
    // Allow left/right modifier keys specifically when bound as Push-to-Talk.
    const bool isModKey = (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
                           vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
                           vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT);
    if (isModKey) {
        if (m_config.pushToTalk.enabled && m_config.pushToTalk.vk == vk && m_onPtt) {
            if (isDown && !m_pttDown) { m_pttDown = true; m_onPtt(true); }
            else if (!isDown && m_pttDown) { m_pttDown = false; m_onPtt(false); }
        }
        return;
    }

    // Suppress OS auto-repeat while a key is held down, while self-healing if a key-up event
    // was ever dropped across UAC/focus/Alt+Shift transitions (>1500 ms safely clears Windows' max 1000 ms repeat delay!).
    if (vk < 256) {
        const ULONGLONG nowTick = GetTickCount64();
        if (isDown) {
            if (m_keyDown[vk] && (nowTick - m_keyDownTick[vk]) < 1500ULL) {
                m_keyDownTick[vk] = nowTick; // refresh while continuously repeating
                return;
            }
            m_keyDown[vk] = true;
            m_keyDownTick[vk] = nowTick;
        } else {
            m_keyDown[vk] = false;
            m_keyDownTick[vk] = 0ULL;
        }
    }

    // Handle Push-to-Talk edge transitions (respect modifiers on press; always release on key-up).
    if (m_config.pushToTalk.enabled && m_config.pushToTalk.vk == vk && m_onPtt) {
        if (isDown && !m_pttDown && Matches(m_config.pushToTalk, vk, ctrl, alt, shift)) {
            m_pttDown = true; m_onPtt(true);
        } else if (!isDown && m_pttDown) {
            m_pttDown = false; m_onPtt(false);
        }
    }

    if (!isDown || !m_onAction) return;

    if (Matches(m_config.toggleRecord, vk, ctrl, alt, shift)) m_onAction(HotkeyAction::ToggleRecord);
    else if (Matches(m_config.toggleReplay, vk, ctrl, alt, shift)) m_onAction(HotkeyAction::ToggleReplay);
    else if (Matches(m_config.saveReplay, vk, ctrl, alt, shift)) m_onAction(HotkeyAction::SaveReplay);
    else if (Matches(m_config.bookmark, vk, ctrl, alt, shift)) m_onAction(HotkeyAction::Bookmark);
    else if (Matches(m_config.muteMic, vk, ctrl, alt, shift)) m_onAction(HotkeyAction::MuteMic);
}

void HotkeyManager::HandleRawInput(HRAWINPUT hRaw) {
    // Fast zero-allocation single-syscall stack buffer (RAWINPUT for kb/mouse is 40-48 bytes).
    alignas(8) uint8_t stackBuf[128];
    UINT size = sizeof(stackBuf);
    const uint8_t* rawPtr = stackBuf;
    std::vector<uint8_t> heapBuf;

    if (GetRawInputData(hRaw, RID_INPUT, stackBuf, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
        size = 0;
        if (GetRawInputData(hRaw, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0 || size > 4096) {
            return;
        }
        heapBuf.resize(size);
        if (GetRawInputData(hRaw, RID_INPUT, heapBuf.data(), &size, sizeof(RAWINPUTHEADER)) != size) {
            return;
        }
        rawPtr = heapBuf.data();
    } else if (size < sizeof(RAWINPUTHEADER)) {
        return;
    }

    const auto* ri = reinterpret_cast<const RAWINPUT*>(rawPtr);
    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

    if (ri->header.dwType == RIM_TYPEKEYBOARD) {
        const auto& kb = ri->data.keyboard;
        uint32_t vk = kb.VKey;
        if (vk == 0xFF) return;
        if (vk == VK_MENU) vk = (kb.Flags & RI_KEY_E0) ? VK_RMENU : VK_LMENU;
        else if (vk == VK_CONTROL) vk = (kb.Flags & RI_KEY_E0) ? VK_RCONTROL : VK_LCONTROL;
        else if (vk == VK_SHIFT) {
            const UINT mapped = MapVirtualKeyW(kb.MakeCode, MAPVK_VSC_TO_VK_EX);
            if (mapped == VK_LSHIFT || mapped == VK_RSHIFT) vk = mapped;
        }
        const bool isDown = (kb.Flags & RI_KEY_BREAK) == 0;
        ProcessKeyEvent(vk, isDown, ctrl, alt, shift);
    } else if (ri->header.dwType == RIM_TYPEMOUSE) {
        // Check BUTTON_4 and BUTTON_5 independently so simultaneous HID mouse flags are never dropped!
        const USHORT bf = ri->data.mouse.usButtonFlags;
        if (bf & RI_MOUSE_BUTTON_4_DOWN) ProcessKeyEvent(VK_XBUTTON1, true, ctrl, alt, shift);
        if (bf & RI_MOUSE_BUTTON_4_UP)   ProcessKeyEvent(VK_XBUTTON1, false, ctrl, alt, shift);
        if (bf & RI_MOUSE_BUTTON_5_DOWN) ProcessKeyEvent(VK_XBUTTON2, true, ctrl, alt, shift);
        if (bf & RI_MOUSE_BUTTON_5_UP)   ProcessKeyEvent(VK_XBUTTON2, false, ctrl, alt, shift);
    }
}

} // namespace zerocap
