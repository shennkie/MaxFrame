#include "ui/overlay_hud.h"

#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace zerocap {

namespace {
constexpr UINT_PTR kToastTimerId = 1;
constexpr const wchar_t* kHudClass = L"ZeroCapOverlayHudClass";
} // namespace

OverlayHud::~OverlayHud() {
    Shutdown();
}

LRESULT CALLBACK OverlayHud::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<OverlayHud*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<OverlayHud*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

    if (msg == WM_TIMER && wp == kToastTimerId) {
        if (GetTickCount64() >= self->m_toastUntil) {
            KillTimer(hwnd, kToastTimerId);
            self->m_toastText.clear();
            self->Repaint();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool OverlayHud::Initialize(HINSTANCE hInst) {
    m_hInst = hInst;
    if (!m_classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &OverlayHud::WndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = kHudClass;
        RegisterClassExW(&wc);
        m_classRegistered = true;
    }
    // Lazy window creation: NEVER create a WS_EX_TOPMOST | WS_EX_LAYERED window unless
    // the user explicitly enables the HUD, so DWM Independent Flip / Direct Flip is never disturbed.
    return true;
}

bool OverlayHud::EnsureWindow() {
    if (m_hwnd) return true;
    if (!m_hInst) return false;
    m_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kHudClass, L"", WS_POPUP,
        16, 16, 260, 44,
        nullptr, nullptr, m_hInst, this);
    if (!m_hwnd) return false;

    // Exclude our status pill from all WGC/DDA video captures (Win10 2004+).
    SetWindowDisplayAffinity(m_hwnd, WDA_EXCLUDEFROMCAPTURE);
    m_lastRenderedLabel.clear();
    return true;
}

void OverlayHud::DestroyHudWindow() {
    if (m_hwnd) {
        KillTimer(m_hwnd, kToastTimerId);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    m_lastRenderedLabel.clear();
    m_lastRenderedMode = HudMode::Hidden;
}

void OverlayHud::EnsureGdiplus() {
    if (m_gdiplusStarted) return;
    Gdiplus::GdiplusStartupInput gi{};
    if (Gdiplus::GdiplusStartup(&m_gdiplusToken, &gi, nullptr) == Gdiplus::Ok) {
        m_gdiplusStarted = true;
    }
}

void OverlayHud::Shutdown() {
    DestroyHudWindow();
    if (m_gdiplusStarted) {
        Gdiplus::GdiplusShutdown(m_gdiplusToken);
        m_gdiplusToken = 0;
        m_gdiplusStarted = false;
    }
}

void OverlayHud::SetEnabled(bool enabled) {
    if (m_enabled == enabled && (enabled || !m_hwnd)) return;
    m_enabled = enabled;
    if (!m_enabled) {
        DestroyHudWindow();
        return;
    }
    Repaint();
}

void OverlayHud::SetStatus(HudMode mode, bool micMuted) {
    m_mode = mode;
    m_micMuted = micMuted;
    if (!m_enabled) {
        DestroyHudWindow();
        return;
    }
    Repaint();
}

void OverlayHud::SetReplayTimer(double bufferedSec, double windowSec) {
    m_bufSec = std::max(0.0, bufferedSec);
    m_winSec = std::max(1.0, windowSec);
    if (!m_enabled) return;
    if (m_mode == HudMode::Replay || m_mode == HudMode::Both) {
        Repaint();
    }
}

void OverlayHud::SetTargetName(const std::wstring& name) {
    std::wstring trimmed = name;
    if (trimmed.size() > 20) trimmed = trimmed.substr(0, 17) + L"...";
    if (trimmed == m_targetName) return;
    m_targetName = std::move(trimmed);
    if (m_enabled && m_mode != HudMode::Hidden) {
        Repaint();
    }
}

void OverlayHud::ShowToast(const std::wstring& text, DWORD durationMs) {
    if (!m_enabled) return;
    m_toastText = text;
    m_toastUntil = GetTickCount64() + durationMs;
    if (EnsureWindow()) {
        SetTimer(m_hwnd, kToastTimerId, 250, nullptr);
    }
    Repaint();
}

void OverlayHud::Repaint() {
    const bool hasToast = !m_toastText.empty() && GetTickCount64() < m_toastUntil;
    if (!m_enabled || (m_mode == HudMode::Hidden && !hasToast)) {
        DestroyHudWindow();
        return;
    }
    if (!EnsureWindow()) return;

    std::wstring label;
    if (hasToast) {
        label = m_toastText;
    } else {
        auto fmtMmSs = [](double sec) -> std::wstring {
            const int total = std::max(0, static_cast<int>(std::floor(sec)));
            wchar_t tb[32]{};
            std::swprintf(tb, 32, L"%02d:%02d", total / 60, total % 60);
            return tb;
        };
        const std::wstring tPart = m_targetName.empty() ? L"" : (L" \x2022 " + m_targetName);
        if (m_mode == HudMode::Both) {
            label = L"REC+RPLY" + tPart + L" \x2022 " + fmtMmSs(m_bufSec) + L"/" + fmtMmSs(m_winSec);
        } else if (m_mode == HudMode::Recording) {
            label = L"REC" + tPart;
        } else if (m_mode == HudMode::Replay) {
            label = L"REPLAY" + tPart + L" \x2022 " + fmtMmSs(m_bufSec) + L"/" + fmtMmSs(m_winSec);
        }
        if (m_micMuted) label += L" [M]";
    }

    if (IsWindowVisible(m_hwnd) && label == m_lastRenderedLabel && m_mode == m_lastRenderedMode) {
        return;
    }
    m_lastRenderedLabel = label;
    m_lastRenderedMode = m_mode;

    const UINT dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96u;
    const float sc = static_cast<float>(dpi > 0 ? dpi : 96u) / 96.0f;
    const int baseW = hasToast ? 280 : std::clamp(static_cast<int>(label.size() * 7 + 52), 124, 340);
    const int w = static_cast<int>(std::lround(baseW * sc));
    const int h = static_cast<int>(std::lround(34.0f * sc));

    EnsureGdiplus();
    if (!m_gdiplusStarted) return;
    {
        HDC screenDc = GetDC(nullptr);
        HDC memDc = CreateCompatibleDC(screenDc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) {
            DeleteDC(memDc);
            ReleaseDC(nullptr, screenDc);
            return;
        }
        HBITMAP oldBmp = static_cast<HBITMAP>(SelectObject(memDc, bmp));

        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        // Dark pill background
        Gdiplus::SolidBrush bg(Gdiplus::Color(200, 14, 17, 23));
        Gdiplus::GraphicsPath path;
        const float r = 16.0f * sc;
        path.AddArc(1.0f, 1.0f, r, r, 180, 90);
        path.AddArc(w - 1.0f - r, 1.0f, r, r, 270, 90);
        path.AddArc(w - 1.0f - r, h - 1.0f - r, r, r, 0, 90);
        path.AddArc(1.0f, h - 1.0f - r, r, r, 90, 90);
        path.CloseFigure();
        g.FillPath(&bg, &path);

        Gdiplus::Pen border(Gdiplus::Color(110, 118, 185, 0), std::max(1.0f, sc));
        g.DrawPath(&border, &path);

        // Status indicator dot (NVIDIA Green = Replay, Red = Recording)
        const Gdiplus::Color dotColor =
            (m_mode == HudMode::Recording || m_mode == HudMode::Both) ? Gdiplus::Color(255, 239, 68, 68)
            : (m_mode == HudMode::Replay) ? Gdiplus::Color(255, 118, 185, 0)
            : Gdiplus::Color(255, 148, 163, 184);
        Gdiplus::SolidBrush dotBrush(dotColor);
        g.FillEllipse(&dotBrush, 12.0f * sc, 11.0f * sc, 12.0f * sc, 12.0f * sc);

        Gdiplus::FontFamily ff(L"Segoe UI");
        Gdiplus::Font font(&ff, 12.0f * sc, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush ink(Gdiplus::Color(255, 241, 245, 249));
        Gdiplus::StringFormat sf;
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        g.DrawString(label.c_str(), -1, &font, Gdiplus::RectF(30.0f * sc, 0.0f, static_cast<float>(w) - 38.0f * sc, static_cast<float>(h)), &sf, &ink);

        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int margin = static_cast<int>(std::lround(20.0f * sc));
        POINT dst{work.right - w - margin, work.top + margin};
        SIZE sz{w, h};
        POINT src{0, 0};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(m_hwnd, screenDc, &dst, &sz, memDc, &src, 0, &bf, ULW_ALPHA);
        if (!IsWindowVisible(m_hwnd)) {
            ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
        }

        SelectObject(memDc, oldBmp);
        DeleteObject(bmp);
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
    }
}

} // namespace zerocap
