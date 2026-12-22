#include "core/watchdog.h"
#include "ui/game_detector.h"
#include "ui/hotkey_manager.h"
#include "ui/overlay_hud.h"
#include "ui/recorder_service.h"
#include "ui/webview_host.h"
#include "updater/github_updater.h"

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <mfapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <winrt/base.h>

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

constexpr UINT WM_TRAY_ICON = WM_APP + 1;
constexpr UINT WM_WAKE_EXISTING = WM_APP + 42;
constexpr UINT WM_APP_STATUS_UPDATE = WM_APP + 55;
constexpr UINT_PTR kMainPollTimerId = 101;
constexpr UINT kTrayIconId = 1;
constexpr const wchar_t* kTrayWndClass = L"MaxFrameTrayHostClass";

struct StatusMsg {
    zerocap::SessionState st = zerocap::SessionState::Idle;
    bool micMuted = false;
    bool hudEnabled = true;
    std::wstring toast;
};

UINT g_taskbarCreatedMsg = 0;

enum MenuCmd : UINT {
    CMD_OPEN = 1001,
    CMD_TOGGLE_RECORD,
    CMD_TOGGLE_REPLAY,
    CMD_TOGGLE_DESKTOP,
    CMD_SAVE_REPLAY,
    CMD_SAVE_30S,
    CMD_BOOKMARK,
    CMD_MUTE_MIC,
    CMD_OPEN_FOLDER,
    CMD_CHECK_UPDATE,
    CMD_EXIT
};

struct AppCtx {
    zerocap::RecorderService* service = nullptr;
    zerocap::WebViewHost* webview = nullptr;
    zerocap::HotkeyManager* hotkeys = nullptr;
    zerocap::OverlayHud* hud = nullptr;
    NOTIFYICONDATAW nid{};
    HICON iconIdle = nullptr;
    HICON iconReplay = nullptr;
    HICON iconRec = nullptr;
    double coldStartMs = 0.0;
    uint32_t pollTick = 0;
    DWORD lastAutoStartedPid = 0;
};

HICON CreateStateTrayIconNoGdiInit(Gdiplus::Color c1, Gdiplus::Color c2, bool showDot, Gdiplus::Color dotColor) {
    HICON icon = nullptr;
    {
        Gdiplus::Bitmap bmp(32, 32, PixelFormat32bppARGB);
        Gdiplus::Graphics g(&bmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        // Stealth obsidian squircle with neon-lime bevel rim
        Gdiplus::GraphicsPath path;
        const float r = 7.0f;
        path.AddArc(1.0f, 1.0f, r, r, 180, 90);
        path.AddArc(31.0f - r, 1.0f, r, r, 270, 90);
        path.AddArc(31.0f - r, 31.0f - r, r, r, 0, 90);
        path.AddArc(1.0f, 31.0f - r, r, r, 90, 90);
        path.CloseFigure();

        Gdiplus::LinearGradientBrush bg(Gdiplus::Point(0, 0), Gdiplus::Point(32, 32),
            Gdiplus::Color(255, 18, 26, 34), Gdiplus::Color(255, 5, 8, 12));
        g.FillPath(&bg, &path);

        Gdiplus::LinearGradientBrush rimBr(Gdiplus::Point(0, 0), Gdiplus::Point(32, 32), c1, Gdiplus::Color(220, 44, 68, 86));
        Gdiplus::Pen rimPen(&rimBr, 1.8f);
        g.DrawPath(&rimPen, &path);

        // Viewfinder corner brackets
        Gdiplus::Pen brkPen(Gdiplus::Color(240, 156, 242, 22), 1.5f);
        g.DrawLine(&brkPen, 4.5f, 8.5f, 4.5f, 4.5f); g.DrawLine(&brkPen, 4.5f, 4.5f, 8.5f, 4.5f);
        g.DrawLine(&brkPen, 23.5f, 4.5f, 27.5f, 4.5f); g.DrawLine(&brkPen, 27.5f, 4.5f, 27.5f, 8.5f);
        g.DrawLine(&brkPen, 4.5f, 23.5f, 4.5f, 27.5f); g.DrawLine(&brkPen, 4.5f, 27.5f, 8.5f, 27.5f);
        g.DrawLine(&brkPen, 23.5f, 27.5f, 27.5f, 27.5f); g.DrawLine(&brkPen, 27.5f, 27.5f, 27.5f, 23.5f);

        // Wicked twin-blade geometric MaxFrame M
        const Gdiplus::PointF mPts[12] = {
            {6.0f, 24.8f}, {8.4f, 7.6f}, {12.5f, 7.6f}, {16.0f, 16.5f},
            {19.5f, 7.6f}, {23.6f, 7.6f}, {26.0f, 24.8f}, {21.6f, 24.8f},
            {20.3f, 14.3f}, {16.0f, 24.3f}, {11.7f, 14.3f}, {10.4f, 24.8f}
        };
        Gdiplus::LinearGradientBrush mBr(Gdiplus::PointF(6.0f, 7.0f), Gdiplus::PointF(26.0f, 25.0f), c1, c2);
        g.FillPolygon(&mBr, mPts, 12);

        const Gdiplus::PointF vPts[6] = {
            {12.5f, 7.6f}, {16.0f, 16.5f}, {19.5f, 7.6f},
            {18.0f, 7.6f}, {16.0f, 13.0f}, {14.0f, 7.6f}
        };
        Gdiplus::SolidBrush cyanBr(Gdiplus::Color(235, 56, 216, 255));
        g.FillPolygon(&cyanBr, vPts, 6);

        if (showDot) {
            Gdiplus::SolidBrush ring(Gdiplus::Color(255, 6, 10, 14));
            g.FillEllipse(&ring, 19.0f, 1.0f, 12.0f, 12.0f);
            Gdiplus::SolidBrush db(dotColor);
            g.FillEllipse(&db, 20.5f, 2.5f, 9.0f, 9.0f);
        }
        bmp.GetHICON(&icon);
    }
    return icon;
}

void ShowTrayBalloon(AppCtx* ctx, const wchar_t* title, const wchar_t* body) {
    if (!ctx || !ctx->nid.hWnd || !title || !body) return;
    NOTIFYICONDATAW bn = ctx->nid;
    bn.uFlags = NIF_INFO;
    bn.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND | NIIF_RESPECT_QUIET_TIME;
    wcsncpy_s(bn.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(bn.szInfo, body, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &bn);
}

void UpdateTrayIconForState(AppCtx* ctx, zerocap::SessionState st) {
    if (!ctx || !ctx->nid.hWnd) return;
    const bool isRec = (st == zerocap::SessionState::Recording || st == zerocap::SessionState::BothActive);
    const bool isRply = (st == zerocap::SessionState::ReplayActive || st == zerocap::SessionState::BothActive);
    const bool isArmed = (st == zerocap::SessionState::ReplayArmed);

    if (isRec) {
        ctx->nid.hIcon = ctx->iconRec ? ctx->iconRec : ctx->iconIdle;
        wcscpy_s(ctx->nid.szTip, isRply ? L"MaxFrame — Recording + Instant Replay" : L"MaxFrame — Recording");
    } else if (isRply) {
        ctx->nid.hIcon = ctx->iconReplay ? ctx->iconReplay : ctx->iconIdle;
        wcscpy_s(ctx->nid.szTip, L"MaxFrame — Instant Replay Active");
    } else if (isArmed) {
        ctx->nid.hIcon = ctx->iconIdle;
        wcscpy_s(ctx->nid.szTip, L"MaxFrame — Replay Armed (Waiting for Game)");
    } else {
        ctx->nid.hIcon = ctx->iconIdle;
        wcscpy_s(ctx->nid.szTip, L"MaxFrame — Hardware Replay for NVIDIA GPUs (Idle)");
    }
    Shell_NotifyIconW(NIM_MODIFY, &ctx->nid);
}

void ShowTrayMenu(HWND hwnd, AppCtx* ctx) {
    HMENU menu = CreatePopupMenu();
    const auto st = ctx->service->State();
    const bool isRec = (st == zerocap::SessionState::Recording || st == zerocap::SessionState::BothActive);
    const bool isRply = (st == zerocap::SessionState::ReplayActive || st == zerocap::SessionState::BothActive);
    const bool isArmed = (st == zerocap::SessionState::ReplayArmed);
    const bool recDesk = ctx->service->GetSettings().recordDesktop;

    AppendMenuW(menu, MF_STRING, CMD_OPEN, L"Open MaxFrame Studio");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_TOGGLE_RECORD, isRec ? L"Stop Recording (Alt+F9)" : L"Start Recording (Alt+F9)");
    AppendMenuW(menu, MF_STRING, CMD_TOGGLE_REPLAY, (isRply || isArmed) ? L"Stop Instant Replay (Alt+Shift+F10)" : L"Start Instant Replay (Alt+Shift+F10)");
    AppendMenuW(menu, MF_STRING | (recDesk ? MF_CHECKED : MF_UNCHECKED), CMD_TOGGLE_DESKTOP, L"Record Desktop (When No Game)");
    AppendMenuW(menu, isRply ? MF_STRING : (MF_STRING | MF_GRAYED), CMD_SAVE_REPLAY, L"Save Full Replay (F10)");
    AppendMenuW(menu, isRply ? MF_STRING : (MF_STRING | MF_GRAYED), CMD_SAVE_30S, L"Save Last 30 Seconds");
    AppendMenuW(menu, (isRec || isRply) ? MF_STRING : (MF_STRING | MF_GRAYED), CMD_BOOKMARK, L"Bookmark Highlight (Alt+B)");
    AppendMenuW(menu, MF_STRING, CMD_MUTE_MIC, ctx->service->IsMicMuted() ? L"Unmute Microphone (Alt+M)" : L"Mute Microphone (Alt+M)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_OPEN_FOLDER, L"Open Clips Folder");
    AppendMenuW(menu, MF_STRING, CMD_CHECK_UPDATE, L"Check for Updates...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_EXIT, L"Exit MaxFrame");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0); // Prevents stuck menu bug on outside click!
    DestroyMenu(menu);
}

LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* ctx = reinterpret_cast<AppCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        ctx = static_cast<AppCtx*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));
        return TRUE;
    }
    if (!ctx) return DefWindowProcW(hwnd, msg, wp, lp);

    if (g_taskbarCreatedMsg && msg == g_taskbarCreatedMsg) {
        Shell_NotifyIconW(NIM_ADD, &ctx->nid);
        return 0;
    }

    switch (msg) {
        case WM_INPUT:
            if (ctx->hotkeys) ctx->hotkeys->HandleRawInput(reinterpret_cast<HRAWINPUT>(lp));
            return 0;
        case WM_APP_STATUS_UPDATE: {
            auto* sm = reinterpret_cast<StatusMsg*>(lp);
            if (sm) {
                UpdateTrayIconForState(ctx, sm->st);
                zerocap::HudMode hm = zerocap::HudMode::Hidden;
                if (sm->st == zerocap::SessionState::BothActive) hm = zerocap::HudMode::Both;
                else if (sm->st == zerocap::SessionState::Recording) hm = zerocap::HudMode::Recording;
                else if (sm->st == zerocap::SessionState::ReplayActive) hm = zerocap::HudMode::Replay;
                if (ctx->hud) {
                    ctx->hud->SetEnabled(sm->hudEnabled);
                    if (sm->hudEnabled) {
                        ctx->hud->SetTargetName(ctx->service->ActiveTargetShortName());
                        ctx->hud->SetStatus(hm, sm->micMuted);
                        if (sm->st == zerocap::SessionState::ReplayActive || sm->st == zerocap::SessionState::BothActive) {
                            ctx->hud->SetReplayTimer(ctx->service->BufferedDurationSec(), ctx->service->ActiveReplayWindowSec());
                        }
                        if (!sm->toast.empty()) ctx->hud->ShowToast(sm->toast);
                    }
                }
                delete sm;
            }
            return 0;
        }
        case WM_TIMER:
            if (wp == kMainPollTimerId && ctx->service) {
                ++ctx->pollTick;
                const auto st = ctx->service->State();
                if (ctx->hud && ctx->hud->IsEnabled()) {
                    ctx->hud->SetTargetName(ctx->service->ActiveTargetShortName());
                    if (st == zerocap::SessionState::ReplayActive || st == zerocap::SessionState::BothActive) {
                        ctx->hud->SetReplayTimer(ctx->service->BufferedDurationSec(), ctx->service->ActiveReplayWindowSec());
                    }
                }
                if (st == zerocap::SessionState::Idle || st == zerocap::SessionState::ReplayArmed) {
                    if ((ctx->pollTick % 3 == 0) && ctx->webview && ctx->webview->IsOpen()) {
                        ctx->webview->PostJson(ctx->service->BuildStateJson());
                    }
                }
                if (ctx->pollTick % 2 == 0) {
                    ctx->service->OnGamePollTick();
                }
            }
            return 0;
        case WM_WAKE_EXISTING:
            ctx->webview->Open(nullptr);
            return 0;
        case WM_TRAY_ICON:
            if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP) ctx->webview->Open(nullptr);
            else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowTrayMenu(hwnd, ctx);
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case CMD_OPEN:          ctx->webview->Open(nullptr); break;
                case CMD_TOGGLE_RECORD:  ctx->service->ToggleRecord(); break;
                case CMD_TOGGLE_REPLAY:  ctx->service->ToggleReplay(); break;
                case CMD_TOGGLE_DESKTOP: ctx->service->ToggleDesktopCapture(); break;
                case CMD_SAVE_REPLAY:    ctx->service->SaveReplayNow(0.0); break;
                case CMD_SAVE_30S:      ctx->service->SaveReplayNow(30.0); break;
                case CMD_BOOKMARK:      ctx->service->AddBookmarkNow(); break;
                case CMD_MUTE_MIC:      ctx->service->ToggleMicMute(); break;
                case CMD_OPEN_FOLDER:   ctx->service->OpenClipsFolder(); break;
                case CMD_CHECK_UPDATE:
                    ctx->webview->Open(nullptr);
                    ctx->service->TriggerUpdateCheckAsync();
                    break;
                case CMD_EXIT: PostQuitMessage(0); break;
                default: break;
            }
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wp) ctx->service->Shutdown();
            return 0;
        case WM_DESTROY: {
            KillTimer(hwnd, kMainPollTimerId);
            MSG qm{};
            while (PeekMessageW(&qm, hwnd, WM_APP_STATUS_UPDATE, WM_APP_STATUS_UPDATE, PM_REMOVE)) {
                delete reinterpret_cast<StatusMsg*>(qm.lParam);
            }
            PostQuitMessage(0);
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void WriteLogFile(const std::wstring& path, const std::string& content) {
    if (path.empty()) return;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(f, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(f);
}

void PumpMessagesForMs(DWORD ms) {
    const ULONGLONG deadline = GetTickCount64() + ms;
    while (GetTickCount64() < deadline) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(10);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    LARGE_INTEGER qpcFreq{}, qpcStart{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool startMinimized = false;
    double benchmarkIdleSec = 0.0;
    double smokeUiSec = 0.0;
    double smokeQaSec = 0.0;
    std::wstring smokeClip;
    std::wstring smokeRename;
    std::wstring outLog;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--minimized") startMinimized = true;
        else if (a == L"--benchmark-idle" && i + 1 < argc) { benchmarkIdleSec = _wtof(argv[++i]); startMinimized = true; }
        else if (a == L"--smoke-ui" && i + 1 < argc) smokeUiSec = _wtof(argv[++i]);
        else if (a == L"--smoke-qa" && i + 1 < argc) smokeQaSec = _wtof(argv[++i]);
        else if (a == L"--smoke-clip" && i + 1 < argc) smokeClip = argv[++i];
        else if (a == L"--smoke-rename" && i + 1 < argc) smokeRename = argv[++i];
        else if (a == L"--out" && i + 1 < argc) outLog = argv[++i];
    }
    if (argv) LocalFree(argv);

    const bool isProbeMode = (benchmarkIdleSec > 0.0 || smokeUiSec > 0.0 || smokeQaSec > 0.0);
    HANDLE singleMutex = nullptr;
    if (!isProbeMode) {
        singleMutex = CreateMutexW(nullptr, TRUE, L"Local\\MaxFrame_SingleInstance");
        if (singleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            // Wake existing tray instance to open its window instead of silently exiting!
            if (HWND existing = FindWindowW(kTrayWndClass, nullptr)) {
                PostMessageW(existing, WM_WAKE_EXISTING, 0, 0);
            }
            CloseHandle(singleMutex);
            return 0;
        }
    }

    winrt::init_apartment(winrt::apartment_type::single_threaded);
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    AppCtx ctx;
    zerocap::RecorderService service;
    zerocap::WebViewHost webview(&service);
    zerocap::HotkeyManager hotkeys;
    zerocap::OverlayHud hud;
    ctx.service = &service;
    ctx.webview = &webview;
    ctx.hotkeys = &hotkeys;
    ctx.hud = &hud;

    service.Initialize(!isProbeMode);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &TrayWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kTrayWndClass;
    RegisterClassExW(&wc);

    // Top-level hidden window (NOT HWND_MESSAGE) so explorer TaskbarCreated broadcasts arrive!
    HWND trayHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW, kTrayWndClass, L"MaxFrameTrayHost", WS_POPUP,
        0, 0, 0, 0, nullptr, nullptr, hInst, &ctx);

    {
        Gdiplus::GdiplusStartupInput gi{};
        ULONG_PTR gdiToken = 0;
        if (Gdiplus::GdiplusStartup(&gdiToken, &gi, nullptr) == Gdiplus::Ok) {
            ctx.iconIdle = CreateStateTrayIconNoGdiInit(Gdiplus::Color(255, 194, 255, 28), Gdiplus::Color(255, 86, 170, 0), false, Gdiplus::Color(0, 0, 0, 0));
            ctx.iconReplay = CreateStateTrayIconNoGdiInit(Gdiplus::Color(255, 194, 255, 28), Gdiplus::Color(255, 86, 170, 0), true, Gdiplus::Color(255, 56, 216, 255));
            ctx.iconRec = CreateStateTrayIconNoGdiInit(Gdiplus::Color(255, 194, 255, 28), Gdiplus::Color(255, 86, 170, 0), true, Gdiplus::Color(255, 239, 68, 68));
            Gdiplus::GdiplusShutdown(gdiToken);
        }
    }

    ctx.nid.cbSize = sizeof(ctx.nid);
    ctx.nid.hWnd = trayHwnd;
    ctx.nid.uID = kTrayIconId;
    ctx.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    ctx.nid.uCallbackMessage = WM_TRAY_ICON;
    ctx.nid.hIcon = ctx.iconIdle ? ctx.iconIdle : LoadIconW(hInst, MAKEINTRESOURCEW(101));
    wcscpy_s(ctx.nid.szTip, L"MaxFrame — Hardware Replay for NVIDIA GPUs (Idle)");
    Shell_NotifyIconW(NIM_ADD, &ctx.nid);

    hud.Initialize(hInst);
    hud.SetEnabled(service.GetSettings().hudEnabled);

    service.SetStatusCallback([trayHwnd, &service](zerocap::SessionState st, bool micMuted, const std::wstring& toast) {
        if (!IsWindow(trayHwnd)) return;
        auto* sm = new StatusMsg{st, micMuted, service.GetSettings().hudEnabled, toast};
        if (!PostMessageW(trayHwnd, WM_APP_STATUS_UPDATE, 0, reinterpret_cast<LPARAM>(sm))) {
            delete sm;
        }
    });

    if (!isProbeMode) {
        SetTimer(trayHwnd, kMainPollTimerId, 1000, nullptr);
        hotkeys.Register(trayHwnd, service.GetEffectiveHotkeyConfig(),
            [&service](zerocap::HotkeyAction a) {
                switch (a) {
                    case zerocap::HotkeyAction::ToggleRecord: service.ToggleRecord(); break;
                    case zerocap::HotkeyAction::ToggleReplay: service.ToggleReplay(); break;
                    case zerocap::HotkeyAction::SaveReplay:   service.SaveReplayNow(0.0); break;
                    case zerocap::HotkeyAction::Bookmark:     service.AddBookmarkNow(); break;
                    case zerocap::HotkeyAction::MuteMic:      service.ToggleMicMute(); break;
                }
            },
            [&service](bool pressed) { service.SetPttActive(pressed); });
        service.SetHotkeyConfigCallback([&hotkeys](const zerocap::HotkeyConfig& hc) {
            hotkeys.UpdateConfig(hc);
        });
    }

    LARGE_INTEGER qpcReady{};
    QueryPerformanceCounter(&qpcReady);
    ctx.coldStartMs = (static_cast<double>(qpcReady.QuadPart - qpcStart.QuadPart) * 1000.0) / static_cast<double>(qpcFreq.QuadPart);

    int exitCode = 0;

    if (benchmarkIdleSec > 0.0) {
        PumpMessagesForMs(static_cast<DWORD>(benchmarkIdleSec * 1000.0));
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
        const double wsMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
        const double peakMb = static_cast<double>(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
        const double privMb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
        char buf[512];
        std::snprintf(buf, sizeof(buf),
            "cold_start_ms=%.2f\nworking_set_mb=%.2f\npeak_working_set_mb=%.2f\nprivate_mb=%.2f\n",
            ctx.coldStartMs, wsMb, peakMb, privMb);
        WriteLogFile(outLog, buf);
        exitCode = (ctx.coldStartMs < 250.0 && wsMb < 25.0) ? 0 : 1;
    } else if (smokeUiSec > 0.0) {
        if (!smokeClip.empty()) webview.SetSmokeClip(smokeClip);
        webview.Open(nullptr);
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(smokeUiSec * 1000.0);
        while (GetTickCount64() < deadline) {
            PumpMessagesForMs(50);
            if (!smokeClip.empty() && webview.PlaybackReportReceived()) break;
        }
        const bool ctrlOk = webview.ControllerReady();
        const bool navOk = webview.NavigationSucceeded();
        const bool pingOk = webview.BridgePingReceived();
        const bool repOk = webview.PlaybackReportReceived();
        const int vw = webview.SmokeVideoWidth();
        const int vh = webview.SmokeVideoHeight();
        const double dur = webview.SmokeDurationSec();
        const double luma = webview.SmokeAvgLuma();
        const std::wstring errW = webview.SmokeError();
        char errU8[512]{};
        if (!errW.empty()) {
            WideCharToMultiByte(CP_UTF8, 0, errW.c_str(), -1, errU8, sizeof(errU8) - 1, nullptr, nullptr);
        }
        if (!outLog.empty()) {
            char buf[1024];
            std::snprintf(buf, sizeof(buf),
                "controller_ready=%d\nnav_ok=%d\nping_ok=%d\nplayback_report=%d\nvideo_width=%d\nvideo_height=%d\nduration=%.3f\navg_luma=%.2f\nerror=%s\n",
                ctrlOk ? 1 : 0, navOk ? 1 : 0, pingOk ? 1 : 0, repOk ? 1 : 0, vw, vh, dur, luma, errU8);
            WriteLogFile(outLog, buf);
        }
        const bool ok = ctrlOk && navOk && pingOk && (smokeClip.empty() || (repOk && vw > 0 && vh > 0 && errW.empty()));
        webview.Close();
        PumpMessagesForMs(300);
        exitCode = ok ? 0 : 1;
    } else if (smokeQaSec > 0.0) {
        webview.SetSmokeQa(smokeClip, smokeRename);
        webview.Open(nullptr);
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(smokeQaSec * 1000.0);
        while (GetTickCount64() < deadline) {
            PumpMessagesForMs(50);
            if (webview.QaReportReceived()) break;
        }
        const bool ctrlOk = webview.ControllerReady();
        const bool navOk = webview.NavigationSucceeded();
        const bool pingOk = webview.BridgePingReceived();
        const bool qaGot = webview.QaReportReceived();
        const bool qaOk = webview.QaOk();
        const std::wstring repW = webview.QaReportJson();
        if (!outLog.empty()) {
            std::string repU8;
            if (!repW.empty()) {
                const int n = WideCharToMultiByte(CP_UTF8, 0, repW.data(), static_cast<int>(repW.size()), nullptr, 0, nullptr, nullptr);
                if (n > 0) {
                    repU8.resize(static_cast<size_t>(n));
                    WideCharToMultiByte(CP_UTF8, 0, repW.data(), static_cast<int>(repW.size()), repU8.data(), n, nullptr, nullptr);
                }
            }
            std::string out = "controller_ready=" + std::to_string(ctrlOk ? 1 : 0) +
                "\nnav_ok=" + std::to_string(navOk ? 1 : 0) +
                "\nping_ok=" + std::to_string(pingOk ? 1 : 0) +
                "\nqa_report=" + std::to_string(qaGot ? 1 : 0) +
                "\nqa_ok=" + std::to_string(qaOk ? 1 : 0) +
                "\nreport_json=" + repU8 + "\n";
            WriteLogFile(outLog, out);
        }
        webview.Close();
        PumpMessagesForMs(300);
        exitCode = (ctrlOk && navOk && pingOk && qaGot && qaOk) ? 0 : 1;
    } else {
        if (service.GetSettings().autoStartReplayOnLaunch) service.ToggleReplay();
        if (!startMinimized) {
            webview.Open(nullptr);
        } else {
            const wchar_t* msg = service.GetSettings().recordDesktop
                ? L"Instant Replay is ready in the tray (Desktop + Game capture)."
                : L"Game-Only Instant Replay is ready - capture starts automatically when a game launches.";
            ShowTrayBalloon(&ctx, L"MaxFrame running in system tray", msg);
        }
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    zerocap::StopAllChimes();
    hud.Shutdown();
    Shell_NotifyIconW(NIM_DELETE, &ctx.nid);
    if (ctx.iconIdle) DestroyIcon(ctx.iconIdle);
    if (ctx.iconReplay) DestroyIcon(ctx.iconReplay);
    if (ctx.iconRec) DestroyIcon(ctx.iconRec);

    webview.Close();
    service.Shutdown();
    if (trayHwnd) DestroyWindow(trayHwnd);

    MFShutdown();
    winrt::uninit_apartment();
    if (singleMutex) {
        ReleaseMutex(singleMutex);
        CloseHandle(singleMutex);
    }
    return exitCode;
}
