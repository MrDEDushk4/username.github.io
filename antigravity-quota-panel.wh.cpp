// ==WindhawkMod==
// @id              antigravity-quota-panel
// @name            Antigravity Quota Panel (Gemini)
// @description     Compact frosted Acrylic-blur Gemini logo & Antigravity quota button using native Windows taskbar DirectWrite font, embedded cleanly next to the tray chevron.
// @version         2.0.0
// @author          Antigravity
// @include         explorer.exe
// @compilerOptions -ld2d1 -ldwrite -ldwmapi -lgdi32 -luser32 -ladvapi32 -lshell32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Antigravity Quota Panel (Gemini) v2.0.0

- **Exact Windows taskbar font**: reads `SPI_GETNONCLIENTMETRICS` (`lfMessageFont`,
  typically `Segoe UI`, Regular `400`, `12px`) and renders via **DirectWrite** for
  pixel-accurate parity with the system clock and language indicator — both on
  the button and inside the flyout card.
- **Real frosted Acrylic blur**: uses DWM `ACCENT_ENABLE_ACRYLICBLURBEHIND` +
  `DwmExtendFrameIntoClientArea` + native Windows 11 rounded corners (`DWMWCP_ROUND`)
  and subtle glass border via Direct2D.
- **Thread-safe**: all UI and D2D/DirectWrite calls execute strictly on
  `Shell_TrayWnd`'s own UI thread; `agy.exe usage --json` runs on a background
  worker thread with `CREATE_NO_WINDOW`.
- **Fullscreen-aware**: hides automatically when a fullscreen app/game covers
  the taskbar.
*/
// ==/WindhawkModReadme==

#include <windows.h>
#include <algorithm>
#include <dwmapi.h>
#include <shellapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// Undocumented DWM accent composition API (used by StartAllBack, TranslucentTB, Windhawk)
enum ACCENT_STATE {
    ACCENT_DISABLED = 0,
    ACCENT_ENABLE_GRADIENT = 1,
    ACCENT_ENABLE_TRANSPARENTGRADIENT = 2,
    ACCENT_ENABLE_BLURBEHIND = 3,
    ACCENT_ENABLE_ACRYLICBLURBEHIND = 4,
    ACCENT_INVALID_STATE = 5
};

struct ACCENT_POLICY {
    ACCENT_STATE AccentState;
    DWORD AccentFlags;
    DWORD GradientColor; // 0xAABBGGRR
    DWORD AnimationId;
};

struct WINDOWCOMPOSITIONATTRIBDATA {
    DWORD Attrib; // WCA_ACCENT_POLICY = 19
    PVOID pvData;
    SIZE_T cbData;
};

using SetWindowCompositionAttribute_t = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_COLOR_NONE
#define DWMWA_COLOR_NONE 0xFFFFFFFE
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

static const wchar_t* kClassName = L"WH_AntigravityQuotaPill";
static const wchar_t* kPopupClassName = L"WH_AntigravityQuotaPopup";
static const UINT WM_APP_UPDATE_DATA = WM_APP + 101;
static const UINT_PTR TIMER_POS = 1;
static const UINT_PTR TIMER_REFRESH = 2;
static const UINT_PTR TIMER_POPUP_ANIM = 3;

static const int IDM_REFRESH = 1001;
static const int IDM_OPEN_CLI = 1002;

struct QuotaEntry {
    std::wstring group;
    std::wstring label;
    int percent;
    std::wstring resetText;
};

struct QuotaState {
    int status; // 0=loading, 1=ok, 2=warn, 3=error
    std::wstring shortText;
    std::wstring updatedTime;
    std::wstring details;
    std::vector<QuotaEntry> entries;
};

struct SystemFontInfo {
    std::wstring family;
    float sizeDip;
    DWRITE_FONT_WEIGHT weight;
};

// Direct2D / DirectWrite resources (strictly created/used/destroyed on Shell_TrayWnd UI thread)
static ID2D1Factory* g_d2dFactory = nullptr;
static IDWriteFactory* g_dwriteFactory = nullptr;
static ID2D1HwndRenderTarget* g_pillRt = nullptr;
static ID2D1HwndRenderTarget* g_popupRt = nullptr;
static SetWindowCompositionAttribute_t g_setWca = nullptr;

static HWND g_pillHwnd = nullptr;
static HWND g_popupHwnd = nullptr;
static HWND g_taskbarHwnd = nullptr;
static bool g_hovered = false;
static bool g_pillVisible = true;
static bool g_classRegistered = false;
static bool g_popupClassRegistered = false;
static std::atomic<bool> g_stopFlag{false};
static std::atomic<bool> g_fetching{false};
static CRITICAL_SECTION g_stateCs;
static QuotaState g_state{0, L"...", L"--:--", L"Загрузка данных agy usage...", {}};

static int g_pillW = 60;
static const int g_pillH = 28;
static int g_lastX = -1;
static int g_lastY = -1;
static int g_lastW = -1;

static int g_popupTargetY = 0;
static int g_popupStartY = 0;
static int g_popupX = 0;
static int g_popupW = 308;
static int g_popupH = 160;
static int g_popupAnimStep = 0;
static void StartPopupClose(HWND hwnd);
static float g_popupContentAlpha = 1.0f;
static bool g_popupClosing = false;
static ULONGLONG g_popupClosedTick = 0;

// ---------------------------------------------------------------------------
// Safe UI-thread dispatch helper (never runs Win32/D2D calls on loader thread)
// ---------------------------------------------------------------------------
using RunFromWindowThreadProc_t = void(WINAPI*)(PVOID parameter);

static UINT g_runFromThreadMsg = 0;
static HHOOK g_callWndProcHook = nullptr;
static RunFromWindowThreadProc_t g_pendingProc = nullptr;
static PVOID g_pendingParam = nullptr;
static DWORD g_pendingThreadId = 0;

static LRESULT CALLBACK CallWndProcHook(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        const auto* cwp = reinterpret_cast<const CWPSTRUCT*>(lParam);
        if (cwp->message == g_runFromThreadMsg && GetCurrentThreadId() == g_pendingThreadId) {
            auto proc = g_pendingProc;
            auto param = g_pendingParam;
            g_pendingProc = nullptr;
            g_pendingParam = nullptr;
            if (proc) {
                proc(param);
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

static bool RunFromWindowThread(HWND hWnd, RunFromWindowThreadProc_t proc, PVOID param) {
    if (!hWnd || !IsWindow(hWnd)) return false;
    DWORD targetTid = GetWindowThreadProcessId(hWnd, nullptr);
    if (targetTid == 0) return false;
    if (targetTid == GetCurrentThreadId()) {
        proc(param);
        return true;
    }

    if (!g_runFromThreadMsg) {
        g_runFromThreadMsg = RegisterWindowMessageW(L"WH_AntigravityQuota_RunOnUI");
    }

    g_pendingProc = proc;
    g_pendingParam = param;
    g_pendingThreadId = targetTid;

    g_callWndProcHook = SetWindowsHookExW(WH_CALLWNDPROC, CallWndProcHook, nullptr, targetTid);
    if (!g_callWndProcHook) {
        g_pendingProc = nullptr;
        g_pendingParam = nullptr;
        return false;
    }

    DWORD_PTR res = 0;
    SendMessageTimeoutW(hWnd, g_runFromThreadMsg, 0, 0,
                        SMTO_ABORTIFHUNG | SMTO_NORMAL, 2000, &res);

    UnhookWindowsHookEx(g_callWndProcHook);
    g_callWndProcHook = nullptr;
    return g_pendingProc == nullptr;
}

// ---------------------------------------------------------------------------
// Theme, exact system font, blur backdrop, and helpers
// ---------------------------------------------------------------------------
static bool IsLightTaskbar() {
    DWORD val = 0;
    DWORD sz = sizeof(val);
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        RegQueryValueExW(hKey, L"SystemUsesLightTheme", nullptr, nullptr,
                         reinterpret_cast<LPBYTE>(&val), &sz);
        RegCloseKey(hKey);
    }
    return val != 0;
}

static SystemFontInfo GetSystemTaskbarFont() {
    SystemFontInfo info{L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_NORMAL};
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, ncm.cbSize, &ncm, 0)) {
        if (ncm.lfMessageFont.lfFaceName[0] != L'\0') {
            info.family = ncm.lfMessageFont.lfFaceName;
        }
        int absH = std::abs(static_cast<int>(ncm.lfMessageFont.lfHeight));
        if (absH >= 9 && absH <= 24) {
            info.sizeDip = static_cast<float>(absH);
        }
        if (ncm.lfMessageFont.lfWeight > 0) {
            info.weight = static_cast<DWRITE_FONT_WEIGHT>(ncm.lfMessageFont.lfWeight);
        }
    }
    return info;
}

static void ApplyGlassBlur(HWND hwnd, bool light, bool hovered, DWORD alphaOverride = 0) {
    if (!hwnd || !IsWindow(hwnd)) return;

    // Extend full client area into DWM glass so D2D transparent clear lets blur show through
    MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);

    // Native Windows 11 rounded corners, matching theme, suppress hard DWM border (D2D draws glass rim)
    DWORD corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    DWORD dark = light ? 0 : 1;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    DWORD noBorder = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &noBorder, sizeof(noBorder));

    if (!g_setWca) {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32) {
            g_setWca = reinterpret_cast<SetWindowCompositionAttribute_t>(
                GetProcAddress(u32, "SetWindowCompositionAttribute"));
        }
    }
    if (!g_setWca) return;

    // Translucent frosted Acrylic tint in 0xAABBGGRR format
    DWORD a = alphaOverride;
    if (a == 0) {
        if (light) a = hovered ? 0x92 : 0x6E;
        else a = hovered ? 0x7A : 0x52;
    }
    DWORD bgr = light
                    ? (hovered ? 0x00F6F3F0 : 0x00F8F6F5)
                    : (hovered ? 0x0034302E : 0x00242220);

    ACCENT_POLICY policy{};
    policy.AccentState = ACCENT_ENABLE_ACRYLICBLURBEHIND;
    policy.AccentFlags = 0;
    policy.GradientColor = (a << 24) | bgr;
    policy.AnimationId = 0;

    WINDOWCOMPOSITIONATTRIBDATA data{};
    data.Attrib = 19; // WCA_ACCENT_POLICY
    data.pvData = &policy;
    data.cbData = sizeof(policy);
    if (!g_setWca(hwnd, &data)) {
        // Fallback to classic blur-behind if acrylic is unavailable
        policy.AccentState = ACCENT_ENABLE_BLURBEHIND;
        g_setWca(hwnd, &data);
    }
}

static bool IsFullscreenOrTaskbarHidden() {
    QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
        if (quns == QUNS_BUSY ||
            quns == QUNS_RUNNING_D3D_FULL_SCREEN ||
            quns == QUNS_PRESENTATION_MODE) {
            return true;
        }
    }
    if (!g_taskbarHwnd || !IsWindow(g_taskbarHwnd) || !IsWindowVisible(g_taskbarHwnd)) {
        return true;
    }
    return false;
}

static std::wstring FindAgyExe() {
    wchar_t localApp[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) > 0) {
        std::wstring p = std::wstring(localApp) + L"\\agy\\bin\\agy.exe";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return p;
        }
    }
    wchar_t found[MAX_PATH] = {};
    if (SearchPathW(nullptr, L"agy.exe", nullptr, MAX_PATH, found, nullptr) > 0) {
        return std::wstring(found);
    }
    return L"";
}

static std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

static std::wstring CurrentTimeHHMM() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16];
    swprintf_s(buf, L"%02d:%02d", st.wHour, st.wMinute);
    return std::wstring(buf);
}

// ---------------------------------------------------------------------------
// `agy usage --json` parser & async fetcher
// ---------------------------------------------------------------------------
static std::wstring ExtractJsonStringField(const std::string& json, const char* key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t k = json.find(needle);
    if (k == std::string::npos) return L"";
    size_t colon = json.find(':', k + needle.size());
    if (colon == std::string::npos) return L"";
    size_t q = json.find('"', colon + 1);
    if (q == std::string::npos) return L"";

    std::string out;
    for (size_t i = q + 1; i < json.size(); i++) {
        char c = json[i];
        if (c == '\\' && i + 1 < json.size()) {
            char nxt = json[++i];
            if (nxt == 'n') out.push_back('\n');
            else if (nxt == 't') out.push_back('\t');
            else if (nxt == 'r') out.push_back('\r');
            else if (nxt == '"') out.push_back('"');
            else if (nxt == '\\') out.push_back('\\');
            else out.push_back(nxt);
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return Utf8ToWide(out);
}

static std::wstring TranslateLimitLabel(const std::wstring& raw) {
    if (raw.find(L"Weekly") != std::wstring::npos) return L"Недельный лимит";
    if (raw.find(L"Five Hour") != std::wstring::npos) return L"5-часовой лимит";
    if (raw.find(L"Daily") != std::wstring::npos) return L"Дневной лимит";
    if (raw.find(L"Monthly") != std::wstring::npos) return L"Месячный лимит";
    return raw;
}

static std::wstring FormatResetTimeLocal(const std::wstring& iso) {
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    if (swscanf_s(iso.c_str(), L"%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc) != 6) {
        return iso;
    }

    SYSTEMTIME utcSt{};
    utcSt.wYear = static_cast<WORD>(yr);
    utcSt.wMonth = static_cast<WORD>(mo);
    utcSt.wDay = static_cast<WORD>(dy);
    utcSt.wHour = static_cast<WORD>(hr);
    utcSt.wMinute = static_cast<WORD>(mn);
    utcSt.wSecond = static_cast<WORD>(sc);

    SYSTEMTIME localSt{};
    SystemTimeToTzSpecificLocalTime(nullptr, &utcSt, &localSt);

    FILETIME ftReset{}, ftNow{};
    SystemTimeToFileTime(&utcSt, &ftReset);
    GetSystemTimeAsFileTime(&ftNow);

    ULARGE_INTEGER uReset{}, uNow{};
    uReset.LowPart = ftReset.dwLowDateTime;
    uReset.HighPart = ftReset.dwHighDateTime;
    uNow.LowPart = ftNow.dwLowDateTime;
    uNow.HighPart = ftNow.dwHighDateTime;

    wchar_t dateBuf[64];
    swprintf_s(dateBuf, L"Сброс %02d.%02d в %02d:%02d",
               localSt.wDay, localSt.wMonth, localSt.wHour, localSt.wMinute);

    if (uReset.QuadPart > uNow.QuadPart) {
        unsigned long long diffSec = (uReset.QuadPart - uNow.QuadPart) / 10000000ULL;
        unsigned long long days = diffSec / 86400ULL;
        unsigned long long hours = (diffSec % 86400ULL) / 3600ULL;
        unsigned long long mins = (diffSec % 3600ULL) / 60ULL;
        wchar_t relBuf[64];
        if (days > 0) {
            swprintf_s(relBuf, L" (через %llu д %llu ч)", days, hours);
        } else if (hours > 0) {
            swprintf_s(relBuf, L" (через %llu ч %llu мин)", hours, mins);
        } else {
            swprintf_s(relBuf, L" (через %llu мин)", mins);
        }
        return std::wstring(dateBuf) + relBuf;
    }
    return std::wstring(dateBuf);
}

static QuotaState ParseUsageOutput(const std::string& out, DWORD exitCode) {
    QuotaState st{};
    st.updatedTime = CurrentTimeHHMM();
    std::string low = ToLowerAscii(out);

    if (exitCode != 0) {
        if (low.find("not eligible") != std::string::npos ||
            low.find("not currently available in your location") != std::string::npos) {
            st.status = 2;
            st.shortText = L"Рег.";
            st.details =
                L"Antigravity CLI: ограничение региона/аккаунта.\n"
                L"Как только доступ будет открыт, здесь появятся проценты.";
            return st;
        }
        if (low.find("not signed in") != std::string::npos ||
            low.find("login") != std::string::npos) {
            st.status = 2;
            st.shortText = L"Вход";
            st.details = L"Нужна авторизация. Нажми ПКМ → Открыть CLI.";
            return st;
        }
        st.status = 3;
        st.shortText = L"Err";
        st.details = Utf8ToWide(out.substr(0, 260));
        return st;
    }

    std::wstring body = ExtractJsonStringField(out, "response");
    if (body.empty()) {
        body = Utf8ToWide(out);
    }

    int lowest = 101;
    size_t start = 0;
    while (start < body.size()) {
        size_t nl = body.find(L'\n', start);
        std::wstring line = (nl == std::wstring::npos) ? body.substr(start) : body.substr(start, nl - start);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        start = (nl == std::wstring::npos) ? body.size() : nl + 1;

        if (line.empty()) continue;

        std::vector<std::wstring> cols;
        size_t cs = 0;
        while (cs <= line.size()) {
            size_t tab = line.find(L'\t', cs);
            cols.push_back((tab == std::wstring::npos) ? line.substr(cs) : line.substr(cs, tab - cs));
            if (tab == std::wstring::npos) break;
            cs = tab + 1;
        }

        if (cols.size() >= 3) {
            int pct = -1;
            if (cols[2].find(L'%') != std::wstring::npos) {
                pct = _wtoi(cols[2].c_str());
            }
            if (pct >= 0 && pct <= 100) {
                QuotaEntry entry{};
                entry.group = cols[0];
                entry.label = TranslateLimitLabel(cols[1]);
                entry.percent = pct;
                entry.resetText = (cols.size() >= 4) ? FormatResetTimeLocal(cols[3]) : L"";
                st.entries.push_back(entry);
                if (pct < lowest) lowest = pct;
            }
        }
    }

    if (st.entries.empty()) {
        size_t pos = 0;
        while (pos < out.size()) {
            size_t p = out.find('%', pos);
            if (p == std::string::npos) break;
            size_t s = p;
            while (s > 0 &&
                   ((out[s - 1] >= '0' && out[s - 1] <= '9') || out[s - 1] == '.')) {
                s--;
            }
            if (s < p) {
                int val = static_cast<int>(std::round(std::atof(out.substr(s, p - s).c_str())));
                if (val >= 0 && val <= 100 && val < lowest) {
                    lowest = val;
                }
            }
            pos = p + 1;
        }
    }

    if (lowest <= 100) {
        wchar_t buf[16];
        swprintf_s(buf, L"%d%%", lowest);
        st.shortText = buf;
        st.status = (lowest <= 10) ? 3 : (lowest <= 25 ? 2 : 1);
    } else {
        st.shortText = L"OK";
        st.status = 1;
    }

    if (!st.entries.empty()) {
        std::wstring d;
        for (size_t i = 0; i < st.entries.size(); i++) {
            if (i > 0) d += L"\n\n";
            d += st.entries[i].group + L" — " + st.entries[i].label + L": " +
                 std::to_wstring(st.entries[i].percent) + L"%";
            if (!st.entries[i].resetText.empty()) {
                d += L"\n" + st.entries[i].resetText;
            }
        }
        st.details = d;
    } else {
        st.details = body.substr(0, 320);
    }
    return st;
}

static QuotaState FetchAgyUsage() {
    std::wstring agy = FindAgyExe();
    if (agy.empty()) {
        return {3, L"No CLI", CurrentTimeHHMM(),
                L"agy.exe не найден в %LOCALAPPDATA%\\agy\\bin или PATH.", {}};
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = nullptr;
    HANDLE hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        return {3, L"Err", CurrentTimeHHMM(), L"CreatePipe failed.", {}};
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + agy + L"\" usage --json";
    BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWrite);

    if (!ok) {
        CloseHandle(hRead);
        return {3, L"Err", CurrentTimeHHMM(), L"Не удалось запустить agy.exe.", {}};
    }

    std::string output;
    char buf[512];
    DWORD bytesRead = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
        output.append(buf, bytesRead);
        if (output.size() > 16384) break;
    }
    CloseHandle(hRead);

    WaitForSingleObject(pi.hProcess, 12000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    return ParseUsageOutput(output, exitCode);
}

static void TriggerRefreshAsync() {
    if (g_stopFlag.load() || g_fetching.exchange(true)) return;
    std::thread([]() {
        QuotaState next = FetchAgyUsage();
        if (!g_stopFlag.load()) {
            EnterCriticalSection(&g_stateCs);
            g_state = next;
            LeaveCriticalSection(&g_stateCs);
            HWND h = g_pillHwnd;
            if (h && IsWindow(h)) {
                PostMessageW(h, WM_APP_UPDATE_DATA, 0, 0);
            }
        }
        g_fetching.store(false);
    }).detach();
}

// ---------------------------------------------------------------------------
// Direct2D + DirectWrite vector rendering (strictly on Shell_TrayWnd UI thread)
// ---------------------------------------------------------------------------
static bool EnsureD2DFactories() {
    if (!g_d2dFactory) {
        HRESULT hr = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory),
            nullptr, reinterpret_cast<void**>(&g_d2dFactory));
        if (FAILED(hr)) return false;
    }
    if (!g_dwriteFactory) {
        HRESULT hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(&g_dwriteFactory));
        if (FAILED(hr)) return false;
    }
    return true;
}

static ID2D1HwndRenderTarget* EnsureRenderTarget(HWND hwnd, ID2D1HwndRenderTarget*& rt) {
    if (!EnsureD2DFactories() || !hwnd || !IsWindow(hwnd)) return nullptr;

    RECT rc{};
    GetClientRect(hwnd, &rc);
    UINT w = static_cast<UINT>(rc.right - rc.left);
    UINT h = static_cast<UINT>(rc.bottom - rc.top);
    if (w == 0 || h == 0) return nullptr;

    if (!rt) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps =
            D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_NONE);
        if (FAILED(g_d2dFactory->CreateHwndRenderTarget(props, hwndProps, &rt))) {
            rt = nullptr;
            return nullptr;
        }
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    } else {
        D2D1_SIZE_U cur = rt->GetPixelSize();
        if (cur.width != w || cur.height != h) {
            rt->Resize(D2D1::SizeU(w, h));
        }
    }
    return rt;
}

static void DrawGeminiSparkleD2D(ID2D1RenderTarget* rt, float x, float y, float size, float alphaMul = 1.0f) {
    if (!g_d2dFactory || !rt) return;

    float cx = x + size * 0.5f;
    float cy = y + size * 0.5f;
    float outer = size * 0.46f;
    float inner = size * 0.095f;

    ID2D1PathGeometry* geom = nullptr;
    if (FAILED(g_d2dFactory->CreatePathGeometry(&geom)) || !geom) return;

    ID2D1GeometrySink* sink = nullptr;
    if (SUCCEEDED(geom->Open(&sink)) && sink) {
        D2D1_POINT_2F tips[4] = {
            D2D1::Point2F(cx, cy - outer),
            D2D1::Point2F(cx + outer, cy),
            D2D1::Point2F(cx, cy + outer),
            D2D1::Point2F(cx - outer, cy),
        };
        D2D1_POINT_2F ctrls[4] = {
            D2D1::Point2F(cx + inner, cy - inner),
            D2D1::Point2F(cx + inner, cy + inner),
            D2D1::Point2F(cx - inner, cy + inner),
            D2D1::Point2F(cx - inner, cy - inner),
        };
        sink->BeginFigure(tips[0], D2D1_FIGURE_BEGIN_FILLED);
        for (int i = 0; i < 4; i++) {
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(ctrls[i], tips[(i + 1) % 4]));
        }
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        sink->Release();
    }

    D2D1_GRADIENT_STOP stops[4] = {
        {0.00f, D2D1::ColorF(66.0f / 255.0f, 133.0f / 255.0f, 244.0f / 255.0f, alphaMul)},
        {0.42f, D2D1::ColorF(109.0f / 255.0f, 108.0f / 255.0f, 245.0f / 255.0f, alphaMul)},
        {0.76f, D2D1::ColorF(168.0f / 255.0f, 85.0f / 255.0f, 247.0f / 255.0f, alphaMul)},
        {1.00f, D2D1::ColorF(236.0f / 255.0f, 72.0f / 255.0f, 153.0f / 255.0f, alphaMul)},
    };
    ID2D1GradientStopCollection* stopCol = nullptr;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 4, &stopCol)) && stopCol) {
        ID2D1LinearGradientBrush* brush = nullptr;
        if (SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(x, y), D2D1::Point2F(x + size, y + size)),
                stopCol, &brush)) &&
            brush) {
            // Soft outer glow
            ID2D1SolidColorBrush* glowBrush = nullptr;
            if (SUCCEEDED(rt->CreateSolidColorBrush(
                    D2D1::ColorF(115.0f / 255.0f, 135.0f / 255.0f, 1.0f, 0.22f * alphaMul), &glowBrush)) &&
                glowBrush) {
                rt->DrawGeometry(geom, glowBrush, 1.6f);
                glowBrush->Release();
            }
            rt->FillGeometry(geom, brush);
            brush->Release();
        }
        stopCol->Release();
    }
    geom->Release();
}

static void MeasurePillWidthOnUI() {
    if (!EnsureD2DFactories()) return;
    QuotaState local;
    EnterCriticalSection(&g_stateCs);
    local = g_state;
    LeaveCriticalSection(&g_stateCs);

    SystemFontInfo fi = GetSystemTaskbarFont();
    IDWriteTextFormat* fmt = nullptr;
    if (FAILED(g_dwriteFactory->CreateTextFormat(
            fi.family.c_str(), nullptr, fi.weight,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            fi.sizeDip, L"", &fmt)) ||
        !fmt) {
        return;
    }

    float textW = 24.0f;
    IDWriteTextLayout* layout = nullptr;
    if (SUCCEEDED(g_dwriteFactory->CreateTextLayout(
            local.shortText.c_str(), static_cast<UINT32>(local.shortText.size()),
            fmt, 200.0f, 40.0f, &layout)) &&
        layout) {
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(layout->GetMetrics(&tm))) {
            textW = tm.width;
        }
        layout->Release();
    }
    fmt->Release();

    // pad_l(8) + icon(14) + gap(5) + text + pad_r(9)
    int w = static_cast<int>(std::ceil(8.0f + 14.0f + 5.0f + textW + 9.0f));
    if (w < 54) w = 54;
    if (w > 116) w = 116;
    g_pillW = w;
}

static void RenderPillOnUI(HWND hwnd) {
    ID2D1HwndRenderTarget* rt = EnsureRenderTarget(hwnd, g_pillRt);
    if (!rt) return;

    D2D1_SIZE_F sz = rt->GetSize();
    bool light = IsLightTaskbar();

    QuotaState local;
    EnterCriticalSection(&g_stateCs);
    local = g_state;
    LeaveCriticalSection(&g_stateCs);

    SystemFontInfo fi = GetSystemTaskbarFont();

    rt->BeginDraw();
    // Transparent clear lets real DWM Acrylic blur show cleanly through the entire button
    rt->Clear(D2D1::ColorF(0, 0, 0, 0.0f));

    // Subtle frosted glass rim matching Windows 11 DWMWCP_ROUND (~8px corner radius)
    D2D1_COLOR_F borderCol = g_hovered
                                 ? (light ? D2D1::ColorF(0, 0, 0, 0.16f) : D2D1::ColorF(1, 1, 1, 0.22f))
                                 : (light ? D2D1::ColorF(0, 0, 0, 0.10f) : D2D1::ColorF(1, 1, 1, 0.13f));
    ID2D1SolidColorBrush* borderBrush = nullptr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(borderCol, &borderBrush)) && borderBrush) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(0.5f, 0.5f, sz.width - 0.5f, sz.height - 0.5f), 8.0f, 8.0f);
        rt->DrawRoundedRectangle(rr, borderBrush, 1.0f);
        borderBrush->Release();
    }

    // Crisp vector Gemini sparkle logo
    DrawGeminiSparkleD2D(rt, 8.0f, (sz.height - 14.0f) * 0.5f, 14.0f, 1.0f);

    // Exact Windows taskbar font (Segoe UI Regular 12px from SPI_GETNONCLIENTMETRICS)
    IDWriteTextFormat* fmt = nullptr;
    if (SUCCEEDED(g_dwriteFactory->CreateTextFormat(
            fi.family.c_str(), nullptr, fi.weight,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            fi.sizeDip, L"", &fmt)) &&
        fmt) {
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

        D2D1_COLOR_F fgCol = light
                                 ? D2D1::ColorF(24.0f / 255.0f, 24.0f / 255.0f, 27.0f / 255.0f, 0.96f)
                                 : D2D1::ColorF(244.0f / 255.0f, 245.0f / 255.0f, 247.0f / 255.0f, 0.96f);
        ID2D1SolidColorBrush* fgBrush = nullptr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(fgCol, &fgBrush)) && fgBrush) {
            D2D1_RECT_F textRc = D2D1::RectF(27.0f, -0.5f, sz.width - 6.0f, sz.height - 0.5f);
            rt->DrawTextW(local.shortText.c_str(), static_cast<UINT32>(local.shortText.size()),
                          fmt, textRc, fgBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            fgBrush->Release();
        }
        fmt->Release();
    }

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        rt->Release();
        g_pillRt = nullptr;
    }
}

static void RenderPopupOnUI(HWND hwnd) {
    ID2D1HwndRenderTarget* rt = EnsureRenderTarget(hwnd, g_popupRt);
    if (!rt) return;

    D2D1_SIZE_F sz = rt->GetSize();
    bool light = IsLightTaskbar();
    float a = g_popupContentAlpha;

    QuotaState local;
    EnterCriticalSection(&g_stateCs);
    local = g_state;
    LeaveCriticalSection(&g_stateCs);

    SystemFontInfo fi = GetSystemTaskbarFont();

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0.0f));

    // Crisp outer glass border
    D2D1_COLOR_F borderCol = light ? D2D1::ColorF(0, 0, 0, 0.12f * a) : D2D1::ColorF(1, 1, 1, 0.14f * a);
    ID2D1SolidColorBrush* borderBrush = nullptr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(borderCol, &borderBrush)) && borderBrush) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(0.5f, 0.5f, sz.width - 0.5f, sz.height - 0.5f), 8.0f, 8.0f);
        rt->DrawRoundedRectangle(rr, borderBrush, 1.0f);
        borderBrush->Release();
    }

    // Header
    DrawGeminiSparkleD2D(rt, 16.0f, 14.0f, 18.0f, a);

    IDWriteTextFormat* fmtTitle = nullptr;
    IDWriteTextFormat* fmtBody = nullptr;
    IDWriteTextFormat* fmtSub = nullptr;
    g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                      fi.sizeDip + 1.0f, L"", &fmtTitle);
    g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                      fi.sizeDip, L"", &fmtBody);
    g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                      fi.sizeDip - 1.0f, L"", &fmtSub);

    D2D1_COLOR_F fgCol = light
                             ? D2D1::ColorF(24.0f / 255.0f, 24.0f / 255.0f, 27.0f / 255.0f, 0.96f * a)
                             : D2D1::ColorF(244.0f / 255.0f, 245.0f / 255.0f, 247.0f / 255.0f, 0.96f * a);
    D2D1_COLOR_F muCol = light
                             ? D2D1::ColorF(95.0f / 255.0f, 99.0f / 255.0f, 104.0f / 255.0f, 0.90f * a)
                             : D2D1::ColorF(185.0f / 255.0f, 190.0f / 255.0f, 198.0f / 255.0f, 0.85f * a);
    D2D1_COLOR_F surfCol = light ? D2D1::ColorF(1, 1, 1, 0.45f * a) : D2D1::ColorF(1, 1, 1, 0.06f * a);
    D2D1_COLOR_F trackCol = light ? D2D1::ColorF(0, 0, 0, 0.10f * a) : D2D1::ColorF(1, 1, 1, 0.12f * a);

    ID2D1SolidColorBrush* fgBrush = nullptr;
    ID2D1SolidColorBrush* muBrush = nullptr;
    ID2D1SolidColorBrush* surfBrush = nullptr;
    ID2D1SolidColorBrush* trackBrush = nullptr;
    rt->CreateSolidColorBrush(fgCol, &fgBrush);
    rt->CreateSolidColorBrush(muCol, &muBrush);
    rt->CreateSolidColorBrush(surfCol, &surfBrush);
    rt->CreateSolidColorBrush(trackCol, &trackBrush);

    if (fmtTitle && fgBrush) {
        fmtTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        const wchar_t* title = L"Antigravity · Gemini";
        rt->DrawTextW(title, static_cast<UINT32>(wcslen(title)),
                      fmtTitle, D2D1::RectF(40.0f, 10.0f, sz.width - 68.0f, 36.0f), fgBrush);
    }
    if (fmtSub && muBrush && !local.updatedTime.empty()) {
        fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmtSub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        rt->DrawTextW(local.updatedTime.c_str(), static_cast<UINT32>(local.updatedTime.size()),
                      fmtSub, D2D1::RectF(sz.width - 72.0f, 10.0f, sz.width - 16.0f, 36.0f), muBrush);
        fmtSub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }

    float y = 44.0f;
    if (!local.entries.empty() && fmtBody && fmtSub && fgBrush && muBrush && surfBrush && trackBrush) {
        for (const auto& entry : local.entries) {
            float boxH = 56.0f;
            D2D1_ROUNDED_RECT box = D2D1::RoundedRect(
                D2D1::RectF(14.0f, y, sz.width - 14.0f, y + boxH), 6.0f, 6.0f);
            rt->FillRoundedRectangle(box, surfBrush);

            D2D1_COLOR_F pctCol = light
                                      ? D2D1::ColorF(22.0f / 255.0f, 163.0f / 255.0f, 74.0f / 255.0f, a)
                                      : D2D1::ColorF(74.0f / 255.0f, 222.0f / 255.0f, 128.0f / 255.0f, a);
            if (entry.percent <= 10) {
                pctCol = light
                             ? D2D1::ColorF(220.0f / 255.0f, 38.0f / 255.0f, 38.0f / 255.0f, a)
                             : D2D1::ColorF(248.0f / 255.0f, 113.0f / 255.0f, 113.0f / 255.0f, a);
            } else if (entry.percent <= 25) {
                pctCol = light
                             ? D2D1::ColorF(217.0f / 255.0f, 119.0f / 255.0f, 6.0f / 255.0f, a)
                             : D2D1::ColorF(251.0f / 255.0f, 191.0f / 255.0f, 36.0f / 255.0f, a);
            }

            std::wstring displayLabel = entry.label;
            if (!entry.group.empty() && entry.group.find(L"Gemini") == std::wstring::npos) {
                displayLabel = entry.group + L" · " + entry.label;
            }
            fmtBody->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            rt->DrawTextW(displayLabel.c_str(), static_cast<UINT32>(displayLabel.size()),
                          fmtBody, D2D1::RectF(24.0f, y + 7.0f, sz.width - 68.0f, y + 25.0f), fgBrush);

            wchar_t pctBuf[16];
            swprintf_s(pctBuf, L"%d%%", entry.percent);
            ID2D1SolidColorBrush* pctBrush = nullptr;
            if (SUCCEEDED(rt->CreateSolidColorBrush(pctCol, &pctBrush)) && pctBrush) {
                fmtBody->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                rt->DrawTextW(pctBuf, static_cast<UINT32>(wcslen(pctBuf)),
                              fmtBody, D2D1::RectF(sz.width - 68.0f, y + 7.0f, sz.width - 24.0f, y + 25.0f), pctBrush);

                // Rounded vector progress bar
                float bx = 24.0f;
                float by = y + 28.0f;
                float bw = sz.width - 48.0f;
                float bh = 4.5f;
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, by, bx + bw, by + bh), 2.25f, 2.25f), trackBrush);
                if (entry.percent > 0) {
                    float fw = bw * (static_cast<float>(entry.percent) / 100.0f);
                    if (fw < 5.0f) fw = 5.0f;
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, by, bx + fw, by + bh), 2.25f, 2.25f), pctBrush);
                }
                pctBrush->Release();
            }

            if (!entry.resetText.empty()) {
                rt->DrawTextW(entry.resetText.c_str(), static_cast<UINT32>(entry.resetText.size()),
                              fmtSub, D2D1::RectF(24.0f, y + 36.0f, sz.width - 24.0f, y + 52.0f), muBrush);
            }
            y += boxH + 8.0f;
        }
    } else if (fmtSub && fgBrush) {
        rt->DrawTextW(local.details.c_str(), static_cast<UINT32>(local.details.size()),
                      fmtSub, D2D1::RectF(16.0f, y, sz.width - 16.0f, sz.height - 16.0f), fgBrush);
    }

    if (fmtTitle) fmtTitle->Release();
    if (fmtBody) fmtBody->Release();
    if (fmtSub) fmtSub->Release();
    if (fgBrush) fgBrush->Release();
    if (muBrush) muBrush->Release();
    if (surfBrush) surfBrush->Release();
    if (trackBrush) trackBrush->Release();

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        rt->Release();
        g_popupRt = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Positioning, fullscreen auto-hide, and window procedures
// ---------------------------------------------------------------------------
static void RepositionPillOnUI(bool force = false) {
    if (!g_pillHwnd || !g_taskbarHwnd || !IsWindow(g_pillHwnd) || !IsWindow(g_taskbarHwnd)) {
        return;
    }

    bool shouldShow = !IsFullscreenOrTaskbarHidden();
    if (shouldShow != g_pillVisible) {
        g_pillVisible = shouldShow;
        if (!shouldShow) {
            if (g_popupHwnd && IsWindow(g_popupHwnd)) {
                StartPopupClose(g_popupHwnd);
            }
            AnimateWindow(g_pillHwnd, 180, AW_SLIDE | AW_HIDE | AW_VER_NEGATIVE);
            return;
        } else {
            AnimateWindow(g_pillHwnd, 180, AW_SLIDE | AW_VER_POSITIVE);
            force = true;
        }
    }
    if (!shouldShow) return;

    HWND notify = FindWindowExW(g_taskbarHwnd, nullptr, L"TrayNotifyWnd", nullptr);
    if (!notify) return;

    RECT tbRect{};
    RECT ntRect{};
    GetWindowRect(g_taskbarHwnd, &tbRect);
    GetWindowRect(notify, &ntRect);

    int tbH = tbRect.bottom - tbRect.top;
    int x = ntRect.left - g_pillW - 6;
    int y = tbRect.top + (tbH - g_pillH) / 2;

    if (force || x != g_lastX || y != g_lastY || g_pillW != g_lastW) {
        g_lastX = x;
        g_lastY = y;
        g_lastW = g_pillW;
        SetWindowPos(g_pillHwnd, HWND_TOPMOST, x, y, g_pillW, g_pillH,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        ApplyGlassBlur(g_pillHwnd, IsLightTaskbar(), g_hovered);
        InvalidateRect(g_pillHwnd, nullptr, FALSE);
    }
}

static void StartPopupClose(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || g_popupClosing) return;
    g_popupClosing = true;
    g_popupAnimStep = static_cast<int>(std::round(std::max(0.0f, std::min(g_popupContentAlpha, 1.0f)) * 9.0f));
    SetTimer(hwnd, TIMER_POPUP_ANIM, 15, nullptr);
}

static LRESULT CALLBACK PopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            RenderPopupOnUI(hwnd);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) {
                StartPopupClose(hwnd);
                return 0;
            }
            break;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                StartPopupClose(hwnd);
                return 0;
            }
            break;

        case WM_TIMER:
            if (wParam == TIMER_POPUP_ANIM) {
                if (g_popupClosing) { if (g_popupAnimStep > 0) --g_popupAnimStep; }
                else if (g_popupAnimStep < 9) ++g_popupAnimStep;
                float t = std::max(0.0f, std::min(static_cast<float>(g_popupAnimStep) / 9.0f, 1.0f));
                float eased = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
                g_popupContentAlpha = eased;
                int ny = g_popupStartY + static_cast<int>(std::round((g_popupTargetY - g_popupStartY) * eased));
                SetWindowPos(hwnd, HWND_TOPMOST, g_popupX, ny, g_popupW, g_popupH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                RenderPopupOnUI(hwnd);
                if (g_popupClosing && g_popupAnimStep == 0) { KillTimer(hwnd, TIMER_POPUP_ANIM); DestroyWindow(hwnd); }
                else if (!g_popupClosing && g_popupAnimStep == 9) KillTimer(hwnd, TIMER_POPUP_ANIM);
                return 0;
            }
            break;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_POPUP_ANIM);
            if (g_popupRt) {
                g_popupRt->Release();
                g_popupRt = nullptr;
            }
            if (g_popupHwnd == hwnd) {
                g_popupHwnd = nullptr;
                g_popupClosedTick = GetTickCount64();
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void TogglePopupOnUI() {
    if (g_popupHwnd && IsWindow(g_popupHwnd)) {
        StartPopupClose(g_popupHwnd);
        return;
    }
    // Prevent re-open when clicking the button triggered WA_INACTIVE moments ago
    if (GetTickCount64() - g_popupClosedTick < 280) {
        return;
    }

    if (!g_popupClassRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PopupWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPopupClassName;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            g_popupClassRegistered = true;
        }
    }

    int count = 0;
    EnterCriticalSection(&g_stateCs);
    count = static_cast<int>(g_state.entries.size());
    LeaveCriticalSection(&g_stateCs);

    g_popupW = 308;
    g_popupH = (count > 0) ? (44 + count * 64 + 8) : 116;

    RECT pr{};
    RECT tb{};
    GetWindowRect(g_pillHwnd, &pr);
    GetWindowRect(g_taskbarHwnd, &tb);

    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    g_popupX = pr.right - g_popupW;
    if (g_popupX < 8) g_popupX = 8;
    if (g_popupX + g_popupW > sw - 8) g_popupX = sw - g_popupW - 8;
    bool isTop = (tb.top < sh / 2);
    g_popupTargetY = isTop ? (tb.bottom + 8) : (tb.top - g_popupH - 8);
    g_popupStartY = isTop ? (g_popupTargetY - 6) : (g_popupTargetY + 6);

    g_popupHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kPopupClassName, L"Antigravity Limits",
        WS_POPUP | WS_VISIBLE,
        g_popupX, g_popupStartY, g_popupW, g_popupH,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

    if (g_popupHwnd) {
        bool light = IsLightTaskbar();
        ApplyGlassBlur(g_popupHwnd, light, false, light ? 0xB8 : 0xA8);
        g_popupAnimStep = 0;
        g_popupClosing = false;
        g_popupContentAlpha = 0.0f;
        RenderPopupOnUI(g_popupHwnd);
        SetTimer(g_popupHwnd, TIMER_POPUP_ANIM, 15, nullptr);
        SetForegroundWindow(g_popupHwnd);
    }
}

static LRESULT CALLBACK PillWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            RenderPillOnUI(hwnd);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_MOUSEMOVE:
            if (!g_hovered) {
                g_hovered = true;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                ApplyGlassBlur(hwnd, IsLightTaskbar(), true);
                RenderPillOnUI(hwnd);
            }
            return 0;

        case WM_MOUSELEAVE:
            g_hovered = false;
            ApplyGlassBlur(hwnd, IsLightTaskbar(), false);
            RenderPillOnUI(hwnd);
            return 0;

        case WM_LBUTTONUP:
            TogglePopupOnUI();
            return 0;

        case WM_RBUTTONUP: {
            POINT pt{};
            GetCursorPos(&pt);
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, IDM_REFRESH, L"Обновить сейчас");
            AppendMenuW(menu, MF_STRING, IDM_OPEN_CLI, L"Открыть CLI (agy)");
            int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                     pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(menu);
            if (cmd == IDM_REFRESH) {
                TriggerRefreshAsync();
            } else if (cmd == IDM_OPEN_CLI) {
                std::wstring agy = FindAgyExe();
                if (!agy.empty()) {
                    std::wstring args = L"/k \"" + agy + L"\"";
                    ShellExecuteW(nullptr, L"open", L"cmd.exe", args.c_str(), nullptr, SW_SHOW);
                }
            }
            return 0;
        }

        case WM_APP_UPDATE_DATA:
            MeasurePillWidthOnUI();
            RepositionPillOnUI(true);
            RenderPillOnUI(hwnd);
            if (g_popupHwnd && IsWindow(g_popupHwnd)) {
                RenderPopupOnUI(g_popupHwnd);
            }
            return 0;

        case WM_SETTINGCHANGE:
            ApplyGlassBlur(hwnd, IsLightTaskbar(), g_hovered);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_TIMER:
            if (wParam == TIMER_POS) {
                RepositionPillOnUI(false);
            } else if (wParam == TIMER_REFRESH) {
                TriggerRefreshAsync();
            }
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_POS);
            KillTimer(hwnd, TIMER_REFRESH);
            if (g_pillRt) {
                g_pillRt->Release();
                g_pillRt = nullptr;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void WINAPI CreatePillOnTaskbarThread(PVOID /*param*/) {
    if (g_stopFlag.load() || g_pillHwnd) return;

    EnsureD2DFactories();

    if (!g_classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PillWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        wc.lpszClassName = kClassName;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            g_classRegistered = true;
        }
    }

    g_lastX = g_lastY = g_lastW = -1;
    g_pillVisible = true;
    // Non-layered WS_POPUP owned by Shell_TrayWnd so DWM Acrylic blur renders natively!
    g_pillHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClassName, L"Antigravity Quota",
        WS_POPUP | WS_VISIBLE,
        0, 0, g_pillW, g_pillH,
        g_taskbarHwnd, nullptr, GetModuleHandleW(nullptr), nullptr);

    if (g_pillHwnd) {
        MeasurePillWidthOnUI();
        ApplyGlassBlur(g_pillHwnd, IsLightTaskbar(), false);
        RepositionPillOnUI(true);
        RenderPillOnUI(g_pillHwnd);
        SetTimer(g_pillHwnd, TIMER_POS, 500, nullptr);
        SetTimer(g_pillHwnd, TIMER_REFRESH, 60000, nullptr);
        TriggerRefreshAsync();
    }
}

static void WINAPI DestroyPillOnTaskbarThread(PVOID /*param*/) {
    if (g_popupHwnd && IsWindow(g_popupHwnd)) {
        DestroyWindow(g_popupHwnd);
    }
    g_popupHwnd = nullptr;
    if (g_popupRt) {
        g_popupRt->Release();
        g_popupRt = nullptr;
    }
    if (g_popupClassRegistered) {
        UnregisterClassW(kPopupClassName, GetModuleHandleW(nullptr));
        g_popupClassRegistered = false;
    }
    if (g_pillHwnd && IsWindow(g_pillHwnd)) {
        DestroyWindow(g_pillHwnd);
    }
    g_pillHwnd = nullptr;
    if (g_pillRt) {
        g_pillRt->Release();
        g_pillRt = nullptr;
    }
    if (g_classRegistered) {
        UnregisterClassW(kClassName, GetModuleHandleW(nullptr));
        g_classRegistered = false;
    }
    if (g_dwriteFactory) {
        g_dwriteFactory->Release();
        g_dwriteFactory = nullptr;
    }
    if (g_d2dFactory) {
        g_d2dFactory->Release();
        g_d2dFactory = nullptr;
    }
}

BOOL Wh_ModInit() {
    InitializeCriticalSection(&g_stateCs);
    g_stopFlag.store(false);

    std::thread([]() {
        for (int i = 0; i < 40 && !g_stopFlag.load(); i++) {
            HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (tray && IsWindow(tray)) {
                g_taskbarHwnd = tray;
                RunFromWindowThread(tray, CreatePillOnTaskbarThread, nullptr);
                return;
            }
            Sleep(250);
        }
    }).detach();

    return TRUE;
}

void Wh_ModUninit() {
    g_stopFlag.store(true);
    if (g_taskbarHwnd && IsWindow(g_taskbarHwnd)) {
        RunFromWindowThread(g_taskbarHwnd, DestroyPillOnTaskbarThread, nullptr);
    }
    g_taskbarHwnd = nullptr;
    DeleteCriticalSection(&g_stateCs);
}
