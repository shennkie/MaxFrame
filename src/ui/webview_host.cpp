#include "ui/webview_host.h"
#include "ui/recorder_service.h"
#include "ui/slowmo_worklet_js.h"
#include "ui/ui_html.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>
#include <nlohmann/json.hpp>

#include <string>
#include <unordered_map>

using json = nlohmann::json;
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace zerocap {

namespace {

std::wstring U8ToWLocal(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WToU8Local(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring UrlDecodeUtf8(const std::wstring& w) {
    const std::string s = WToU8Local(w);
    std::string decoded;
    decoded.reserve(s.size());
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hexVal(s[i + 1]);
            const int lo = hexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            decoded.push_back(' ');
            continue;
        }
        decoded.push_back(s[i]);
    }
    return U8ToWLocal(decoded);
}

// Pure C++ result passed from background audio extraction worker back to STA UI thread
// (ZERO STA WebView2 COM pointers ever touch or get released from MTA worker threads!).
struct AudioResourceResult {
    uint64_t reqId = 0;
    std::vector<uint8_t> wavBytes;
    double actualStartSec = 0.0;
    double durationSec = 0.0;
    bool ok = false;
};

struct PendingAudioReq {
    ComPtr<ICoreWebView2WebResourceRequestedEventArgs> args;
    ComPtr<ICoreWebView2Deferral> deferral;
};

} // namespace

struct WebViewHost::Impl {
    ComPtr<ICoreWebView2Environment> env;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> webview;
    EventRegistrationToken msgToken{};
    EventRegistrationToken navToken{};
    EventRegistrationToken navStartToken{};
    EventRegistrationToken newWinToken{};
    EventRegistrationToken fullScreenToken{};
    EventRegistrationToken webResToken{};
    uint64_t nextAudioReqId = 1;
    std::unordered_map<uint64_t, PendingAudioReq> pendingAudioReqs;
};

WebViewHost::WebViewHost(RecorderService* service, std::function<void()> onClosed)
    : m_service(service), m_onClosed(std::move(onClosed)),
      m_alive(std::make_shared<std::atomic<bool>>(true)),
      m_minimized(std::make_shared<std::atomic<bool>>(false)),
      m_impl(new Impl()) {}

WebViewHost::~WebViewHost() {
    m_alive->store(false, std::memory_order_release);
    Close();
    delete m_impl;
    m_impl = nullptr;
}

constexpr UINT WM_WEBVIEW_POST_JSON = WM_APP + 77;
constexpr UINT WM_WEBVIEW_AUDIO_DONE = WM_APP + 78;

LRESULT CALLBACK WebViewHost::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<WebViewHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<WebViewHost*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_WEBVIEW_POST_JSON: {
            auto* payload = reinterpret_cast<std::wstring*>(lp);
            if (payload) {
                self->PostJson(*payload);
                delete payload;
            }
            return 0;
        }
        case WM_WEBVIEW_AUDIO_DONE: {
            auto* ar = reinterpret_cast<AudioResourceResult*>(lp);
            if (ar) {
                if (self->m_impl) {
                    auto it = self->m_impl->pendingAudioReqs.find(ar->reqId);
                    if (it != self->m_impl->pendingAudioReqs.end()) {
                        PendingAudioReq req = std::move(it->second);
                        self->m_impl->pendingAudioReqs.erase(it);
                        if (self->m_impl->env && req.args) {
                            ComPtr<ICoreWebView2WebResourceResponse> resp;
                            if (ar->ok && !ar->wavBytes.empty()) {
                                ComPtr<IStream> strm;
                                strm.Attach(SHCreateMemStream(ar->wavBytes.data(), static_cast<UINT>(ar->wavBytes.size())));
                                wchar_t hdrs[320];
                                std::swprintf(hdrs, 320,
                                    L"Content-Type: audio/wav\r\nAccess-Control-Allow-Origin: https://app.zerocap.local\r\nAccess-Control-Expose-Headers: X-Audio-Start, X-Audio-Duration\r\nCache-Control: no-store\r\nX-Audio-Start: %.6f\r\nX-Audio-Duration: %.6f",
                                    ar->actualStartSec, ar->durationSec);
                                if (strm && SUCCEEDED(self->m_impl->env->CreateWebResourceResponse(strm.Get(), 200, L"OK", hdrs, &resp)) && resp) {
                                    req.args->put_Response(resp.Get());
                                }
                            } else {
                                if (SUCCEEDED(self->m_impl->env->CreateWebResourceResponse(nullptr, 404, L"Not Found", L"Access-Control-Allow-Origin: https://app.zerocap.local", &resp)) && resp) {
                                    req.args->put_Response(resp.Get());
                                }
                            }
                        }
                        if (req.deferral) req.deferral->Complete();
                    }
                }
                delete ar;
            }
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = 880;
            mmi->ptMinTrackSize.y = 560;
            return 0;
        }
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) {
                self->SetMinimizedState(true);
            } else {
                self->SetMinimizedState(false);
                self->ResizeWebView();
            }
            return 0;
        case WM_CLOSE:
            self->CleanupWebView();
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY: {
            // Drain queued WM_WEBVIEW_POST_JSON / WM_WEBVIEW_AUDIO_DONE messages to avoid leaks.
            MSG qm{};
            while (PeekMessageW(&qm, hwnd, WM_WEBVIEW_POST_JSON, WM_WEBVIEW_POST_JSON, PM_REMOVE)) {
                delete reinterpret_cast<std::wstring*>(qm.lParam);
            }
            while (PeekMessageW(&qm, hwnd, WM_WEBVIEW_AUDIO_DONE, WM_WEBVIEW_AUDIO_DONE, PM_REMOVE)) {
                delete reinterpret_cast<AudioResourceResult*>(qm.lParam);
            }
            self->CleanupWebView();
            self->m_hwnd = nullptr;
            if (self->m_onClosed) self->m_onClosed();
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool WebViewHost::Open(HWND ownerHwnd) {
    if (m_hwnd) {
        if (IsIconic(m_hwnd)) ShowWindow(m_hwnd, SW_RESTORE);
        else ShowWindow(m_hwnd, SW_SHOW);
        SetForegroundWindow(m_hwnd);
        return true;
    }

    m_alive->store(true, std::memory_order_release);
    m_minimized->store(false, std::memory_order_release);
    m_suspended = false;
    m_controllerReady.store(false, std::memory_order_release);
    m_navSucceeded.store(false, std::memory_order_release);
    m_bridgePingReceived.store(false, std::memory_order_release);
    m_playbackReportReceived.store(false, std::memory_order_release);
    m_qaReportReceived.store(false, std::memory_order_release);
    m_qaOk.store(false, std::memory_order_release);
    m_smokeVideoWidth.store(0, std::memory_order_release);
    m_smokeVideoHeight.store(0, std::memory_order_release);
    m_smokeDurationSec.store(0.0, std::memory_order_release);
    m_smokeAvgLuma.store(0.0, std::memory_order_release);
    m_smokeWaAudioSec.store(0.0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_smokeMutex);
        m_smokeError.clear();
        m_qaReportJson.clear();
    }
    m_isFullScreen = false;

    static bool classReg = false;
    static HICON s_iconBig = nullptr;
    static HICON s_iconSmall = nullptr;
    const wchar_t* clsName = L"MaxFrameMainWindowClass";
    HINSTANCE hMod = GetModuleHandleW(nullptr);
    if (!classReg) {
        s_iconBig = static_cast<HICON>(LoadImageW(hMod, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
        s_iconSmall = static_cast<HICON>(LoadImageW(hMod, MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &WebViewHost::WndProc;
        wc.hInstance = hMod;
        wc.lpszClassName = clsName;
        wc.hIcon = s_iconBig;
        wc.hIconSm = s_iconSmall;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = CreateSolidBrush(RGB(8, 11, 13));
        RegisterClassExW(&wc);
        classReg = true;
    }

    m_hwnd = CreateWindowExW(
        0, clsName, L"MaxFrame — Hardware Instant Replay & Clip Studio",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 800,
        ownerHwnd, nullptr, hMod, this);
    if (!m_hwnd) return false;
    if (s_iconBig) SendMessageW(m_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(s_iconBig));
    if (s_iconSmall) SendMessageW(m_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(s_iconSmall));

    BOOL dark = TRUE;
    if (FAILED(DwmSetWindowAttribute(m_hwnd, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(m_hwnd, 19, &dark, sizeof(dark));
    }

    ShowWindow(m_hwnd, SW_SHOW);
    UpdateWindow(m_hwnd);
    InitWebView2();
    return true;
}

void WebViewHost::Close() {
    m_alive->store(false, std::memory_order_release);
    if (m_hwnd) {
        CleanupWebView();
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void WebViewHost::CleanupWebView() {
    if (m_service) m_service->SetEventCallback(nullptr);
    if (m_impl) {
        // Complete & release any in-flight STA deferrals strictly on the UI STA thread!
        for (auto& kv : m_impl->pendingAudioReqs) {
            if (kv.second.deferral) kv.second.deferral->Complete();
        }
        m_impl->pendingAudioReqs.clear();
        if (m_impl->webview) {
            m_impl->webview->remove_WebMessageReceived(m_impl->msgToken);
            m_impl->webview->remove_NavigationCompleted(m_impl->navToken);
            m_impl->webview->remove_NavigationStarting(m_impl->navStartToken);
            m_impl->webview->remove_NewWindowRequested(m_impl->newWinToken);
            m_impl->webview->remove_ContainsFullScreenElementChanged(m_impl->fullScreenToken);
            m_impl->webview->remove_WebResourceRequested(m_impl->webResToken);
            m_impl->webview.Reset();
        }
        if (m_impl->controller) {
            m_impl->controller->Close();
            m_impl->controller.Reset();
        }
        m_impl->env.Reset();
    }
    SetProcessWorkingSetSizeEx(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
}

void WebViewHost::ResizeWebView() {
    if (m_hwnd && m_impl && m_impl->controller) {
        RECT bounds{};
        GetClientRect(m_hwnd, &bounds);
        m_impl->controller->put_Bounds(bounds);
    }
}

void WebViewHost::SetFullScreen(bool enable) {
    if (!m_hwnd || enable == m_isFullScreen) return;
    if (enable) {
        m_savedStyle = static_cast<DWORD>(GetWindowLongPtrW(m_hwnd, GWL_STYLE));
        m_savedExStyle = static_cast<DWORD>(GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE));
        m_savedPlacement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(m_hwnd, &m_savedPlacement);

        MONITORINFO mi{sizeof(MONITORINFO)};
        if (GetMonitorInfoW(MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
            SetWindowLongPtrW(m_hwnd, GWL_STYLE, m_savedStyle & ~WS_OVERLAPPEDWINDOW);
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, m_savedExStyle & ~(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE));
            SetWindowPos(m_hwnd, HWND_TOP,
                mi.rcMonitor.left, mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            m_isFullScreen = true;
        }
    } else {
        SetWindowLongPtrW(m_hwnd, GWL_STYLE, m_savedStyle);
        SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, m_savedExStyle);
        SetWindowPlacement(m_hwnd, &m_savedPlacement);
        SetWindowPos(m_hwnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        m_isFullScreen = false;
    }
    ResizeWebView();
}

void WebViewHost::SetMinimizedState(bool minimized) {
    m_minimized->store(minimized, std::memory_order_release);
    if (!m_impl || !m_impl->controller || !m_impl->webview) return;

    if (minimized) {
        PostJson(L"{\"type\":\"trimMemory\"}");
        m_impl->controller->put_IsVisible(FALSE);
        ComPtr<ICoreWebView2_19> wv19;
        if (SUCCEEDED(m_impl->webview.As(&wv19)) && wv19) {
            wv19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
        }
        if (!m_suspended) {
            ComPtr<ICoreWebView2_3> wv3;
            if (SUCCEEDED(m_impl->webview.As(&wv3)) && wv3) {
                m_suspended = true;
                wv3->TrySuspend(Callback<ICoreWebView2TrySuspendCompletedHandler>(
                    [](HRESULT, BOOL) -> HRESULT { return S_OK; }).Get());
            }
        }
        SetProcessWorkingSetSizeEx(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
    } else {
        ComPtr<ICoreWebView2_19> wv19;
        if (SUCCEEDED(m_impl->webview.As(&wv19)) && wv19) {
            wv19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL);
        }
        if (m_suspended) {
            ComPtr<ICoreWebView2_3> wv3;
            if (SUCCEEDED(m_impl->webview.As(&wv3)) && wv3) {
                wv3->Resume();
            }
            m_suspended = false;
        }
        m_impl->controller->put_IsVisible(TRUE);
        if (m_service) {
            PostJson(m_service->BuildStateJson());
        }
    }
}

void WebViewHost::PostJson(const std::wstring& jsonStr) {
    if (m_minimized && m_minimized->load(std::memory_order_acquire)) return;
    if (m_impl && m_impl->webview) {
        m_impl->webview->PostWebMessageAsJson(jsonStr.c_str());
    }
}

void WebViewHost::UpdateClipsFolderMapping(const std::wstring& dir) {
    if (!m_impl || !m_impl->webview || dir.empty()) return;
    ComPtr<ICoreWebView2_3> wv3;
    if (SUCCEEDED(m_impl->webview.As(&wv3)) && wv3) {
        wv3->SetVirtualHostNameToFolderMapping(
            L"clips.zerocap.local",
            dir.c_str(),
            COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
    }
}

void WebViewHost::InitWebView2() {
    std::wstring userDataDir;
    if (m_service && m_service->IsPortableMode()) {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring d(exe);
        d = d.substr(0, d.find_last_of(L"\\/")) + L"\\Data\\WebView2";
        SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);
        userDataDir = d;
    } else {
        PWSTR localAppData = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
            userDataDir = std::wstring(localAppData) + L"\\MaxFrame\\WebView2";
            CoTaskMemFree(localAppData);
            SHCreateDirectoryExW(nullptr, userDataDir.c_str(), nullptr);
        }
    }

    HWND hwnd = m_hwnd;
    auto alive = m_alive;
    auto minimized = m_minimized;

    auto envOpts = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (envOpts) {
        // Disable Chromium DirectComposition MPO hardware overlays so keeping the Studio window
        // open alongside DXGI Desktop Duplication on 240Hz G-SYNC OLED / RTX 50-series displays
        // never triggers Windows 11 MPO promotion/demotion or VRR handshake flashes!
        envOpts->put_AdditionalBrowserArguments(
            L"--autoplay-policy=no-user-gesture-required "
            L"--disable-direct-composition-video-overlays "
            L"--disable-features=DirectCompositionOverlay,UseSkiaGraphite "
            L"--disk-cache-size=8388608 "
            L"--media-cache-size=8388608 "
            L"--js-flags=--max-old-space-size=96");
    }

    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr,
        userDataDir.empty() ? nullptr : userDataDir.c_str(),
        envOpts.Get(),
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this, hwnd, alive, minimized](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                if (!alive->load(std::memory_order_acquire) || !m_hwnd || m_hwnd != hwnd) return S_OK;
                if (FAILED(result) || !env) {
                    const int r = MessageBoxW(hwnd,
                        L"Microsoft Edge WebView2 Runtime is required to display the MaxFrame interface.\n\nOpen the official Microsoft download page?",
                        L"MaxFrame — WebView2 Runtime Required", MB_YESNO | MB_ICONWARNING);
                    if (r == IDYES) {
                        ShellExecuteW(nullptr, L"open", L"https://developer.microsoft.com/en-us/microsoft-edge/webview2/", nullptr, nullptr, SW_SHOW);
                    }
                    return result;
                }
                m_impl->env = env;

                return env->CreateCoreWebView2Controller(
                    hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [this, hwnd, alive, minimized](HRESULT ctrlRes, ICoreWebView2Controller* controller) -> HRESULT {
                            if (!alive->load(std::memory_order_acquire) || !m_hwnd || m_hwnd != hwnd) return S_OK;
                            if (FAILED(ctrlRes) || !controller) return ctrlRes;
                            m_impl->controller = controller;
                            m_impl->controller->get_CoreWebView2(&m_impl->webview);
                            if (!m_impl->webview) return E_FAIL;

                            ComPtr<ICoreWebView2Settings> settings;
                            if (SUCCEEDED(m_impl->webview->get_Settings(&settings)) && settings) {
                                settings->put_IsStatusBarEnabled(FALSE);
                                settings->put_AreDefaultContextMenusEnabled(FALSE);
                                settings->put_AreDevToolsEnabled(FALSE);
                                settings->put_IsZoomControlEnabled(FALSE);
                                ComPtr<ICoreWebView2Settings3> s3;
                                if (SUCCEEDED(settings.As(&s3)) && s3) {
                                    s3->put_AreBrowserAcceleratorKeysEnabled(FALSE); // Blocks F5 / Ctrl+R blank-page bug!
                                }
                            }

                            ComPtr<ICoreWebView2_3> wv3;
                            if (m_service && SUCCEEDED(m_impl->webview.As(&wv3)) && wv3) {
                                wv3->SetVirtualHostNameToFolderMapping(
                                    L"clips.zerocap.local",
                                    m_service->ClipsDir().c_str(),
                                    COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                            }

                            // Modern Secure Origin (https://app.zerocap.local/) enables real-time AudioWorkletNode
                            // on Chromium's dedicated audio thread + https://audio.zerocap.local/ serves verified
                            // 48 kHz IEEE Float32 WAV windows without loading 200MB+ MP4s into browser RAM!
                            m_impl->webview->AddWebResourceRequestedFilter(
                                L"https://app.zerocap.local/*",
                                COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                            m_impl->webview->AddWebResourceRequestedFilter(
                                L"https://audio.zerocap.local/*",
                                COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                            m_impl->webview->add_WebResourceRequested(
                                Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                                    [this, hwnd, alive](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                                        if (!alive->load(std::memory_order_acquire) || !m_service || !args || !m_impl || !m_impl->env) return S_OK;
                                        ComPtr<ICoreWebView2WebResourceRequest> req;
                                        LPWSTR uriRaw = nullptr;
                                        if (FAILED(args->get_Request(&req)) || !req || FAILED(req->get_Uri(&uriRaw)) || !uriRaw) {
                                            return S_OK;
                                        }
                                        std::wstring uri(uriRaw);
                                        CoTaskMemFree(uriRaw);

                                        static constexpr const wchar_t* kAppPrefix = L"https://app.zerocap.local/";
                                        if (uri.rfind(kAppPrefix, 0) == 0) {
                                            const std::wstring path = uri.substr(wcslen(kAppPrefix));
                                            ComPtr<ICoreWebView2WebResourceResponse> resp;
                                            if (path.rfind(L"slowmo-worklet.js", 0) == 0) {
                                                const std::string js = GetSlowMoWorkletJs();
                                                ComPtr<IStream> strm;
                                                strm.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(js.data()), static_cast<UINT>(js.size())));
                                                if (strm && SUCCEEDED(m_impl->env->CreateWebResourceResponse(
                                                    strm.Get(), 200, L"OK",
                                                    L"Content-Type: application/javascript; charset=utf-8\r\nCache-Control: no-store", &resp)) && resp) {
                                                    args->put_Response(resp.Get());
                                                }
                                            } else {
                                                const std::string html = WToU8Local(GetZeroCapUiHtml());
                                                ComPtr<IStream> strm;
                                                strm.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(html.data()), static_cast<UINT>(html.size())));
                                                if (strm && SUCCEEDED(m_impl->env->CreateWebResourceResponse(
                                                    strm.Get(), 200, L"OK",
                                                    L"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store", &resp)) && resp) {
                                                    args->put_Response(resp.Get());
                                                }
                                            }
                                            return S_OK;
                                        }

                                        static constexpr const wchar_t* kPrefix = L"https://audio.zerocap.local/";
                                        const size_t pLen = wcslen(kPrefix);
                                        if (uri.rfind(kPrefix, 0) != 0) return S_OK;

                                        std::wstring rest = uri.substr(pLen);
                                        std::wstring query;
                                        const size_t qPos = rest.find(L'?');
                                        if (qPos != std::wstring::npos) {
                                            query = rest.substr(qPos + 1);
                                            rest = rest.substr(0, qPos);
                                        }
                                        const std::wstring clipName = UrlDecodeUtf8(rest);
                                        double startSec = 0.0;
                                        double durSec = 45.0;
                                        auto parseParam = [&](const std::wstring& key, double& dst) {
                                            const std::wstring needle = key + L"=";
                                            size_t pos = query.find(needle);
                                            if (pos != std::wstring::npos) {
                                                dst = _wtof(query.c_str() + pos + needle.size());
                                            }
                                        };
                                        parseParam(L"start", startSec);
                                        parseParam(L"dur", durSec);

                                        ComPtr<ICoreWebView2Deferral> deferral;
                                        if (FAILED(args->GetDeferral(&deferral)) || !deferral) return S_OK;

                                        const uint64_t reqId = m_impl->nextAudioReqId++;
                                        m_impl->pendingAudioReqs.emplace(reqId, PendingAudioReq{args, deferral});

                                        m_service->RunAudioExtractTask([this, hwnd, alive, clipName, startSec, durSec, reqId]() {
                                            auto* ar = new AudioResourceResult();
                                            ar->reqId = reqId;
                                            ar->ok = m_service->ExtractClipAudioWav(
                                                clipName, startSec, durSec, ar->wavBytes, ar->actualStartSec, ar->durationSec);
                                            if (!alive->load(std::memory_order_acquire) || !IsWindow(hwnd) ||
                                                !PostMessageW(hwnd, WM_WEBVIEW_AUDIO_DONE, 0, reinterpret_cast<LPARAM>(ar))) {
                                                delete ar;
                                            }
                                        });
                                        return S_OK;
                                    }).Get(),
                                &m_impl->webResToken);

                            // Block external navigations / file drag-and-drop leaving our secure SPA origin.
                            m_impl->webview->add_NavigationStarting(
                                Callback<ICoreWebView2NavigationStartingEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                                        LPWSTR uri = nullptr;
                                        if (args && SUCCEEDED(args->get_Uri(&uri)) && uri) {
                                            std::wstring u(uri);
                                            CoTaskMemFree(uri);
                                            if (u.rfind(L"https://app.zerocap.local/", 0) != 0) {
                                                args->put_Cancel(TRUE);
                                            }
                                        }
                                        return S_OK;
                                    }).Get(),
                                &m_impl->navStartToken);

                            m_impl->webview->add_NewWindowRequested(
                                Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                                        if (args) args->put_Handled(TRUE);
                                        return S_OK;
                                    }).Get(),
                                &m_impl->newWinToken);

                            m_impl->webview->add_ContainsFullScreenElementChanged(
                                Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>(
                                    [this, alive](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                                        if (!alive->load(std::memory_order_acquire)) return S_OK;
                                        BOOL fs = FALSE;
                                        if (sender && SUCCEEDED(sender->get_ContainsFullScreenElement(&fs))) {
                                            SetFullScreen(fs != FALSE);
                                        }
                                        return S_OK;
                                    }).Get(),
                                &m_impl->fullScreenToken);

                            m_impl->webview->add_NavigationCompleted(
                                Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                    [this, alive](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                                        if (!alive->load(std::memory_order_acquire)) return S_OK;
                                        BOOL ok = FALSE;
                                        if (args) args->get_IsSuccess(&ok);
                                        m_navSucceeded.store(ok != FALSE, std::memory_order_release);
                                        return S_OK;
                                    }).Get(),
                                &m_impl->navToken);

                            m_impl->webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [this, alive](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        if (!alive->load(std::memory_order_acquire)) return S_OK;
                                        LPWSTR raw = nullptr;
                                        if (SUCCEEDED(args->TryGetWebMessageAsString(&raw)) && raw) {
                                            std::wstring msg(raw);
                                            CoTaskMemFree(raw);
                                            try {
                                                const json parsed = json::parse(WToU8Local(msg));
                                                const std::string cmd = parsed.value("cmd", std::string());
                                                if (cmd == "ping") {
                                                    m_bridgePingReceived.store(true, std::memory_order_release);
                                                } else if (cmd == "playbackReport") {
                                                    m_smokeVideoWidth.store(parsed.value("videoWidth", 0), std::memory_order_release);
                                                    m_smokeVideoHeight.store(parsed.value("videoHeight", 0), std::memory_order_release);
                                                    m_smokeDurationSec.store(parsed.value("duration", 0.0), std::memory_order_release);
                                                    m_smokeAvgLuma.store(parsed.value("avgLuma", 0.0), std::memory_order_release);
                                                    m_smokeWaAudioSec.store(parsed.value("waAudioSec", 0.0), std::memory_order_release);
                                                    {
                                                        std::lock_guard<std::mutex> lock(m_smokeMutex);
                                                        m_smokeError = U8ToWLocal(parsed.value("error", std::string()));
                                                    }
                                                    m_playbackReportReceived.store(true, std::memory_order_release);
                                                    return S_OK;
                                                } else if (cmd == "qaReport") {
                                                    m_qaOk.store(parsed.value("ok", false), std::memory_order_release);
                                                    {
                                                        std::lock_guard<std::mutex> lock(m_smokeMutex);
                                                        m_qaReportJson = msg;
                                                    }
                                                    m_qaReportReceived.store(true, std::memory_order_release);
                                                    return S_OK;
                                                }
                                                if (m_service) m_service->HandleUiCommand(msg);
                                                if (cmd == "pickFolder" && m_service) {
                                                    UpdateClipsFolderMapping(m_service->ClipsDir());
                                                }
                                                if (cmd == "init") {
                                                    if (m_smokeQaMode) {
                                                        json qa = {
                                                            {"type", "smokeQa"},
                                                            {"clipLarge", WToU8Local(m_smokeClip)},
                                                            {"clipRename", WToU8Local(m_smokeRenameClip)}
                                                        };
                                                        PostJson(U8ToWLocal(qa.dump()));
                                                    } else if (!m_smokeClip.empty()) {
                                                        json sp = {{"type", "smokePlay"}, {"name", WToU8Local(m_smokeClip)}};
                                                        PostJson(U8ToWLocal(sp.dump()));
                                                    }
                                                }
                                            } catch (...) {}
                                        }
                                        return S_OK;
                                    }).Get(),
                                &m_impl->msgToken);

                            if (m_service) {
                                m_service->SetEventCallback([hwnd, alive, minimized](const std::wstring& jsonStr) {
                                    if (!alive->load(std::memory_order_acquire) || !IsWindow(hwnd)) return;
                                    // Skip live telemetry updates while Studio window is minimized/suspended (0% UI GPU!).
                                    if (minimized->load(std::memory_order_acquire) &&
                                        jsonStr.find(L"\"type\":\"state\"") != std::wstring::npos) {
                                        return;
                                    }
                                    auto* copy = new std::wstring(jsonStr);
                                    if (!PostMessageW(hwnd, WM_WEBVIEW_POST_JSON, 0, reinterpret_cast<LPARAM>(copy))) {
                                        delete copy;
                                    }
                                });
                            }

                            ResizeWebView();
                            m_impl->controller->put_IsVisible(TRUE);
                            m_controllerReady.store(true, std::memory_order_release);
                            m_impl->webview->Navigate(L"https://app.zerocap.local/index.html");
                            return S_OK;
                        }).Get());
            }).Get());

    if (FAILED(hr)) {
        MessageBoxW(hwnd, L"WebView2 initialization failed. Ensure Microsoft Edge WebView2 Runtime is installed.",
                    L"MaxFrame — UI Error", MB_OK | MB_ICONERROR);
    }
}

} // namespace zerocap
