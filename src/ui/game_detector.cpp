#include "ui/game_detector.h"

#include <dwmapi.h>
#include <algorithm>
#include <cwctype>
#include <vector>

namespace zerocap {

namespace {

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::wstring SanitizeName(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        if (std::iswalnum(c) || c == L'-' || c == L'_') out.push_back(c);
        else if (c == L' ' && !out.empty() && out.back() != L'_') out.push_back(L'_');
    }
    if (out.size() > 32) out.resize(32);
    return out;
}

bool IsIgnoredProcess(const std::wstring& exeLower) {
    static const wchar_t* kIgnore[] = {
        L"explorer.exe", L"shellexperiencehost.exe", L"searchhost.exe", L"startmenuexperiencehost.exe",
        L"applicationframehost.exe", L"lockapp.exe", L"dwm.exe", L"taskmgr.exe", L"textinputhost.exe",
        L"consent.exe", L"mstsc.exe", L"powerpnt.exe", L"obs64.exe",
        L"chrome.exe", L"msedge.exe", L"firefox.exe", L"brave.exe", L"opera.exe",
        L"discord.exe", L"steam.exe", L"steamwebhelper.exe", L"epicgameslauncher.exe",
        L"gameoverlayui.exe", L"nvidia overlay.exe", L"nvcontainer.exe", L"gamebar.exe", L"overwolf.exe",
        L"wallpaper32.exe", L"wallpaper64.exe",
        L"code.exe", L"devenv.exe", L"windowsterminal.exe",
        L"maxframe.exe", L"maxframe_cli.exe",
        L"zerocap.exe", L"zerocap_cli.exe", L"vlc.exe", L"mpv.exe", L"spotify.exe", L"notepad.exe"
    };
    for (const auto* ig : kIgnore) {
        if (exeLower == ig) return true;
    }
    return false;
}

std::wstring ResolveExeForPid(DWORD pid) {
    std::wstring exe;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProc) {
        wchar_t path[MAX_PATH]{};
        DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(hProc, 0, path, &sz)) {
            std::wstring full(path, sz);
            const size_t sl = full.find_last_of(L"\\/");
            exe = (sl != std::wstring::npos) ? full.substr(sl + 1) : full;
        }
        CloseHandle(hProc);
    }
    return exe;
}

std::wstring FriendlyFallbackForExe(const std::wstring& exeLower, const std::wstring& stem) {
    if (exeLower == L"r5apex.exe" || exeLower == L"r5apex_dx12.exe") return L"Apex Legends";
    if (exeLower == L"valorant-win64-shipping.exe") return L"VALORANT";
    if (exeLower == L"cs2.exe") return L"Counter-Strike 2";
    if (exeLower == L"fortniteclient-win64-shipping.exe") return L"Fortnite";
    if (exeLower == L"cod.exe") return L"Call of Duty";
    if (exeLower == L"overwatch.exe") return L"Overwatch 2";
    if (exeLower == L"marvel-win64-shipping.exe") return L"Marvel Rivals";
    if (exeLower == L"tslgame.exe" || exeLower == L"pubg.exe") return L"PUBG";
    if (exeLower == L"discovery.exe" || exeLower == L"thefinals.exe") return L"THE FINALS";
    if (exeLower == L"rainbowsix.exe") return L"Rainbow Six Siege";
    if (exeLower == L"rocketleague.exe") return L"Rocket League";
    if (exeLower == L"gta5.exe" || exeLower == L"gta5_enhanced.exe") return L"GTA V";
    return stem;
}

DetectedGame BuildDetectedGameForHwnd(HWND hwnd, bool requireFullscreenOrKnown, bool allowAnyExe) {
    DetectedGame res;
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return res;

    // Reject cloaked UWP apps & windows living on other Virtual Desktops!
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return res;
    }

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0) return res;
    if ((exStyle & WS_EX_LAYERED) != 0 && (exStyle & WS_EX_TRANSPARENT) != 0) return res;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return res;

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return res;
    const LONG w = wr.right - wr.left;
    const LONG h = wr.bottom - wr.top;
    if (w < 200 || h < 150) return res;

    const std::wstring exe = ResolveExeForPid(pid);
    if (exe.empty()) return res;
    const std::wstring exeLower = ToLower(exe);
    if (!allowAnyExe && IsIgnoredProcess(exeLower)) return res;

    const bool known = IsKnownGameExe(exe);
    if (requireFullscreenOrKnown && !known) {
        // Do not misdetect maximized standard desktop apps (Excel/Photoshop on secondary monitors) as games!
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        if ((style & WS_CAPTION) == WS_CAPTION) return res;
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(mon, &mi)) return res;
        const bool coversMonitor =
            wr.left <= mi.rcMonitor.left + 4 &&
            wr.top <= mi.rcMonitor.top + 4 &&
            wr.right >= mi.rcMonitor.right - 4 &&
            wr.bottom >= mi.rcMonitor.bottom - 4;
        if (!coversMonitor) return res;
    }

    wchar_t titleBuf[128]{};
    GetWindowTextW(hwnd, titleBuf, 128);
    std::wstring stem = exe;
    const size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos) stem = stem.substr(0, dot);

    std::wstring disp = titleBuf[0] ? std::wstring(titleBuf) : FriendlyFallbackForExe(exeLower, stem);
    if (disp.size() > 36) disp = disp.substr(0, 33) + L"...";
    if (disp.empty()) disp = stem;

    res.isGame = true;
    res.pid = pid;
    res.hwnd = hwnd;
    res.exeName = exe;
    res.displayTitle = disp;
    res.title = SanitizeName(disp);
    if (res.title.empty()) res.title = SanitizeName(stem);
    return res;
}

} // namespace

bool IsKnownGameExe(const std::wstring& exeName) {
    const std::wstring l = ToLower(exeName);
    static const wchar_t* kGames[] = {
        L"r5apex.exe", L"r5apex_dx12.exe",
        L"valorant-win64-shipping.exe", L"cs2.exe",
        L"fortniteclient-win64-shipping.exe", L"cod.exe",
        L"overwatch.exe", L"destiny2.exe", L"tslgame.exe",
        L"bf2042.exe", L"eldenring.exe", L"cyberpunk2077.exe",
        L"marvel-win64-shipping.exe", L"deadlock.exe",
        L"helldivers2.exe", L"rainbowsix.exe", L"rocketleague.exe",
        L"league of legends.exe", L"dota2.exe",
        L"escapefromtarkov.exe", L"rustclient.exe",
        L"gta5.exe", L"gta5_enhanced.exe",
        L"discovery.exe", L"thefinals.exe", L"arcraiders.exe",
        L"warframe.x64.exe", L"pubg.exe", L"haloinfinite.exe",
        L"palworld-win64-shipping.exe"
    };
    for (const auto* g : kGames) {
        if (l == g) return true;
    }
    return false;
}

bool IsIgnoredGameExe(const std::wstring& exeName) {
    if (exeName.empty()) return true;
    return IsIgnoredProcess(ToLower(exeName));
}

bool IsProcessAlive(DWORD pid) {
    if (pid == 0) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD exitCode = 0;
    const BOOL ok = GetExitCodeProcess(hProc, &exitCode);
    CloseHandle(hProc);
    return ok && exitCode == STILL_ACTIVE;
}

DetectedGame DetectForegroundGame() {
    return BuildDetectedGameForHwnd(GetForegroundWindow(), true, false);
}

DetectedGame DetectActiveGame() {
    DetectedGame fg = DetectForegroundGame();
    if (fg.isGame) return fg;

    struct ScanCtx {
        DetectedGame bestKnown;
        int64_t bestKnownArea = 0;
        DetectedGame bestFs;
        int64_t bestFsArea = 0;
    } ctx;

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<ScanCtx*>(lp);
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
        DetectedGame g = BuildDetectedGameForHwnd(hwnd, true, false);
        if (!g.isGame) return TRUE;
        RECT wr{};
        GetWindowRect(hwnd, &wr);
        const int64_t area = static_cast<int64_t>(std::max<LONG>(0, wr.right - wr.left)) *
                             static_cast<int64_t>(std::max<LONG>(0, wr.bottom - wr.top));
        if (IsKnownGameExe(g.exeName)) {
            if (area > c->bestKnownArea) {
                c->bestKnown = std::move(g);
                c->bestKnownArea = area;
            }
        } else {
            if (area > c->bestFsArea) {
                c->bestFs = std::move(g);
                c->bestFsArea = area;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.bestKnown.isGame) return ctx.bestKnown;
    return ctx.bestFs;
}

DetectedGame FindWindowByExe(const std::wstring& exeName) {
    if (exeName.empty()) return {};
    struct FindCtx {
        std::wstring targetLower;
        DetectedGame best;
        int64_t bestArea = 0;
    } ctx{ToLower(exeName), {}, 0};

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<FindCtx*>(lp);
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == GetCurrentProcessId()) return TRUE;
        const std::wstring exe = ResolveExeForPid(pid);
        if (exe.empty() || ToLower(exe) != c->targetLower) return TRUE;
        DetectedGame g = BuildDetectedGameForHwnd(hwnd, false, true);
        if (!g.isGame) return TRUE;
        RECT wr{};
        GetWindowRect(hwnd, &wr);
        const int64_t area = static_cast<int64_t>(std::max<LONG>(0, wr.right - wr.left)) *
                             static_cast<int64_t>(std::max<LONG>(0, wr.bottom - wr.top));
        if (area > c->bestArea) {
            c->best = std::move(g);
            c->bestArea = area;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return ctx.best;
}

uint32_t EnforceClipsStorageQuota(const std::wstring& clipsDir, double maxGb) {
    if (clipsDir.empty() || maxGb <= 0.0) return 0;
    const uint64_t limitBytes = static_cast<uint64_t>(maxGb * 1024.0 * 1024.0 * 1024.0);

    struct Entry {
        std::wstring fullPath;
        uint64_t size;
        ULONGLONG mtime;
    };
    std::vector<Entry> files;
    uint64_t totalBytes = 0;

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((clipsDir + L"\\*.mp4").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            ULARGE_INTEGER sz{}, mt{};
            sz.LowPart = fd.nFileSizeLow; sz.HighPart = fd.nFileSizeHigh;
            mt.LowPart = fd.ftLastWriteTime.dwLowDateTime; mt.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            totalBytes += sz.QuadPart;
            files.push_back({clipsDir + L"\\" + fd.cFileName, sz.QuadPart, mt.QuadPart});
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    if (totalBytes <= limitBytes) return 0;
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });

    uint32_t deleted = 0;
    for (const auto& f : files) {
        if (totalBytes <= limitBytes) break;
        if (DeleteFileW(f.fullPath.c_str())) {
            totalBytes = (f.size < totalBytes) ? (totalBytes - f.size) : 0;
            ++deleted;
        }
    }
    return deleted;
}

} // namespace zerocap
