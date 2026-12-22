#pragma once

#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace zerocap {

class RecorderService;

// On-demand Win32 + Edge WebView2 UI window.
// Destroys WebView2 completely on close so tray daemon stays < 25 MB Working Set RAM.
// Hardened with lifetime token (no async UAF), blocked F5/Ctrl+R/external nav/file-drop,
// WM_GETMINMAXINFO, DPI-aware fullscreen, and friendly missing-runtime dialog.
class WebViewHost {
public:
    WebViewHost(RecorderService* service, std::function<void()> onClosed = nullptr);
    ~WebViewHost();

    WebViewHost(const WebViewHost&) = delete;
    WebViewHost& operator=(const WebViewHost&) = delete;

    bool Open(HWND ownerHwnd = nullptr);
    void Close();
    bool IsOpen() const { return m_hwnd != nullptr; }

    void PostJson(const std::wstring& json);
    void UpdateClipsFolderMapping(const std::wstring& dir);

    void SetSmokeClip(const std::wstring& clipName) { m_smokeClip = clipName; }
    void SetSmokeQa(const std::wstring& clipLarge, const std::wstring& clipRename) {
        m_smokeQaMode = true;
        m_smokeClip = clipLarge;
        m_smokeRenameClip = clipRename;
    }
    bool ControllerReady() const { return m_controllerReady.load(std::memory_order_acquire); }
    bool NavigationSucceeded() const { return m_navSucceeded.load(std::memory_order_acquire); }
    bool BridgePingReceived() const { return m_bridgePingReceived.load(std::memory_order_acquire); }
    bool PlaybackReportReceived() const { return m_playbackReportReceived.load(std::memory_order_acquire); }
    bool QaReportReceived() const { return m_qaReportReceived.load(std::memory_order_acquire); }
    bool QaOk() const { return m_qaOk.load(std::memory_order_acquire); }
    int SmokeVideoWidth() const { return m_smokeVideoWidth.load(std::memory_order_acquire); }
    int SmokeVideoHeight() const { return m_smokeVideoHeight.load(std::memory_order_acquire); }
    double SmokeDurationSec() const { return m_smokeDurationSec.load(std::memory_order_acquire); }
    double SmokeAvgLuma() const { return m_smokeAvgLuma.load(std::memory_order_acquire); }
    double SmokeWaAudioSec() const { return m_smokeWaAudioSec.load(std::memory_order_acquire); }
    std::wstring SmokeError() const { std::lock_guard<std::mutex> lock(m_smokeMutex); return m_smokeError; }
    std::wstring QaReportJson() const { std::lock_guard<std::mutex> lock(m_smokeMutex); return m_qaReportJson; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void InitWebView2();
    void ResizeWebView();
    void CleanupWebView();
    void SetFullScreen(bool enable);
    void SetMinimizedState(bool minimized);

    RecorderService* m_service = nullptr;
    std::function<void()> m_onClosed;
    HWND m_hwnd = nullptr;
    std::shared_ptr<std::atomic<bool>> m_alive;
    std::shared_ptr<std::atomic<bool>> m_minimized;
    bool m_suspended = false;

    bool m_isFullScreen = false;
    DWORD m_savedStyle = 0;
    DWORD m_savedExStyle = 0;
    WINDOWPLACEMENT m_savedPlacement{sizeof(WINDOWPLACEMENT)};

    struct Impl;
    Impl* m_impl = nullptr;

    std::atomic<bool> m_controllerReady{false};
    std::atomic<bool> m_navSucceeded{false};
    std::atomic<bool> m_bridgePingReceived{false};
    std::wstring m_smokeClip;
    std::wstring m_smokeRenameClip;
    bool m_smokeQaMode = false;
    std::atomic<bool> m_playbackReportReceived{false};
    std::atomic<bool> m_qaReportReceived{false};
    std::atomic<bool> m_qaOk{false};
    std::atomic<int> m_smokeVideoWidth{0};
    std::atomic<int> m_smokeVideoHeight{0};
    std::atomic<double> m_smokeDurationSec{0.0};
    std::atomic<double> m_smokeAvgLuma{0.0};
    std::atomic<double> m_smokeWaAudioSec{0.0};
    mutable std::mutex m_smokeMutex;
    std::wstring m_smokeError;
    std::wstring m_qaReportJson;
};

} // namespace zerocap
