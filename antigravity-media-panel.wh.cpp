// ==WindhawkMod==
// @id              antigravity-media-panel
// @name            Antigravity Media Panel
// @description     Frosted Acrylic-blur Now Playing taskbar widget with custom card flyout, diagonal next-track banner, shuffle/repeat, album/artist, seek bar, and live Core Audio volume slider.
// @version         2.1.0
// @author          Antigravity
// @include         explorer.exe
// @compilerOptions -lwindowsapp -lole32 -luuid -lwindowscodecs -ld2d1 -ldwrite -ldwmapi -lgdi32 -luser32 -ladvapi32 -lshell32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Antigravity Media Panel v2.0.0

Compact frosted Acrylic-blur Now Playing taskbar pill + custom mini-player card:

- **Top hero banner**: full-width rounded album cover (or zoomed vinyl record fallback).
- **Centered metadata**: `Название трека` and `Автор - Альбом` using the exact
  system taskbar font (`SPI_GETNONCLIENTMETRICS` via DirectWrite).
- **Diagonal split "Следующий трек" card**: clicking skips directly to the next track.
  *(Note: Windows SMTC does not expose upcoming queue metadata from external
  players, so the slanted strip shows the active player name and next-track hint.)*
- **5-button transport row**: Shuffle (`⇅`), Prev (`«`), Play/Pause (`▶`/`⏸`),
  Next (`»`), Repeat (`↻` cycles Off → List → Track).
- **Seek progress bar** (clickable & draggable) with `-remaining` and `duration`.
- **System volume slider** (Core Audio `IAudioEndpointVolume`): drag the bottom
  slider in the card, click the speaker icon to mute, or **scroll the mouse wheel**
  over the taskbar pill or flyout to adjust volume ±4%.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- position: left
  $name: Position on taskbar
  $options:
  - left: Left side of taskbar
  - right: Right side (next to tray / Antigravity Quota Panel)
- pillWidth: 218
  $name: Panel width (px)
- hideWhenIdle: false
  $name: Hide when no media session is active
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace winrt::Windows::Media;
using namespace winrt::Windows::Media::Control;
using namespace winrt::Windows::Storage::Streams;

// Undocumented DWM accent composition API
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

static const wchar_t* kMediaClass = L"WH_AntigravityMediaPill";
static const wchar_t* kMediaPopupClass = L"WH_AntigravityMediaPopup";
static const UINT WM_APP_MEDIA_UPDATE = WM_APP + 201;

static const UINT_PTR TIMER_POS = 1;
static const UINT_PTR TIMER_ANIM = 2;
static const UINT_PTR TIMER_POPUP_ANIM = 3;

static const int IDM_PLAY_PAUSE = 2001;
static const int IDM_PREV = 2002;
static const int IDM_NEXT = 2003;
static const int IDM_MUTE = 2004;

enum MediaCmd : int {
    CMD_NONE = 0,
    CMD_TOGGLE = 1,
    CMD_PREV = 2,
    CMD_NEXT = 3,
    CMD_SEEK = 4,
    CMD_SHUFFLE = 5,
    CMD_REPEAT = 6,
};

struct MediaState {
    bool hasSession = false;
    bool isPlaying = false;
    bool shuffleActive = false;
    int repeatMode = 0; // 0=None, 1=Track, 2=List
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    std::wstring sourceApp;
    int64_t posMs = 0;
    int64_t durMs = 0;
    uint32_t artW = 0;
    uint32_t artH = 0;
    uint64_t artRevision = 0;
    std::vector<uint8_t> artBgra; // Premultiplied BGRA (4 bytes/pixel)
};

struct SystemFontInfo {
    std::wstring family;
    float sizeDip;
    DWRITE_FONT_WEIGHT weight;
};

struct Settings {
    bool alignRight = false;
    int pillWidth = 218;
    bool hideWhenIdle = false;
};

// Flyout layout constants (compact clean card)
static const int kPopupW = 320;
static const int kPopupH = 240;
static const float kHeroH = 88.0f;
static const float kCtrlY = 164.0f;
static const float kSeekY = 194.0f;
static const float kVolY = 224.0f;
static const float kVolW = 104.0f;

static Settings g_settings;
static CRITICAL_SECTION g_stateCs;
static MediaState g_state;
static std::atomic<bool> g_stopFlag{false};
static std::atomic<int> g_pendingCmd{CMD_NONE};
static std::atomic<int64_t> g_pendingSeekMs{0};
static std::atomic<bool> g_workerDone{false};
static HANDLE g_cmdEvent = nullptr;

// Core Audio cached state (updated safely from worker/actions)
static std::atomic<float> g_volumeScalar{0.5f};
static std::atomic<bool> g_volumeMuted{false};

// UI-thread only resources
static ID2D1Factory* g_d2dFactory = nullptr;
static IDWriteFactory* g_dwriteFactory = nullptr;
static ID2D1HwndRenderTarget* g_pillRt = nullptr;
static ID2D1HwndRenderTarget* g_popupRt = nullptr;
static ID2D1Bitmap* g_pillArtBmp = nullptr;
static ID2D1Bitmap* g_popupArtBmp = nullptr;
static uint64_t g_pillArtRev = 0;
static uint64_t g_popupArtRev = 0;
static SetWindowCompositionAttribute_t g_setWca = nullptr;

static HWND g_pillHwnd = nullptr;
static HWND g_popupHwnd = nullptr;
static HWND g_taskbarHwnd = nullptr;
static bool g_classRegistered = false;
static bool g_popupClassRegistered = false;
static bool g_hovered = false;
static bool g_pillVisible = true;
static bool g_animTimerActive = false;

static int g_pillW = 218;
static const int g_pillH = 32;
static int g_lastX = -1;
static int g_lastY = -1;
static int g_lastW = -1;

static float g_wavePhase = 0.0f;
static float g_waveLevel = 0.0f;
static float g_vinylAngle = 0.0f;

static int g_popupX = 0;
static int g_popupTargetY = 0;
static int g_popupStartY = 0;
static int g_popupAnimStep = 0;
static void StartPopupClose(HWND hwnd);
static float g_popupContentAlpha = 1.0f;
static bool g_popupClosing = false;
static int g_popupHover = 0; // 0=none, 1=shuffle, 2=prev, 3=play, 4=next, 5=repeat, 6=nextCard, 7=mute
static bool g_draggingSeek = false;
static bool g_draggingVol = false;
static ULONGLONG g_popupClosedTick = 0;

// ---------------------------------------------------------------------------
// Safe UI-thread dispatch helper
// ---------------------------------------------------------------------------
using RunFromWindowThreadProc_t = void(WINAPI*)(PVOID parameter);

static UINT g_runMsg = 0;
static HHOOK g_hook = nullptr;
static RunFromWindowThreadProc_t g_pendingProc = nullptr;
static PVOID g_pendingParam = nullptr;
static DWORD g_pendingTid = 0;

static LRESULT CALLBACK CallWndProcHook(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        const auto* cwp = reinterpret_cast<const CWPSTRUCT*>(lParam);
        if (cwp->message == g_runMsg && GetCurrentThreadId() == g_pendingTid) {
            auto proc = g_pendingProc;
            auto param = g_pendingParam;
            g_pendingProc = nullptr;
            g_pendingParam = nullptr;
            if (proc) proc(param);
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

static bool RunFromWindowThread(HWND hWnd, RunFromWindowThreadProc_t proc, PVOID param) {
    if (!hWnd || !IsWindow(hWnd)) return false;
    DWORD tid = GetWindowThreadProcessId(hWnd, nullptr);
    if (!tid) return false;
    if (tid == GetCurrentThreadId()) {
        proc(param);
        return true;
    }
    if (!g_runMsg) g_runMsg = RegisterWindowMessageW(L"WH_AntigravityMedia_RunOnUI");
    g_pendingProc = proc;
    g_pendingParam = param;
    g_pendingTid = tid;
    g_hook = SetWindowsHookExW(WH_CALLWNDPROC, CallWndProcHook, nullptr, tid);
    if (!g_hook) {
        g_pendingProc = nullptr;
        g_pendingParam = nullptr;
        return false;
    }
    DWORD_PTR res = 0;
    SendMessageTimeoutW(hWnd, g_runMsg, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 2000, &res);
    UnhookWindowsHookEx(g_hook);
    g_hook = nullptr;
    return g_pendingProc == nullptr;
}

// ---------------------------------------------------------------------------
// Core Audio system volume helpers
// ---------------------------------------------------------------------------
static bool WithEndpointVolume(const std::function<void(IAudioEndpointVolume*)>& fn) {
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioEndpointVolume* vol = nullptr;
    bool ok = false;

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool needUninit = SUCCEEDED(hrCo);

    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en))) &&
        en) {
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) && dev) {
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(&vol))) &&
                vol) {
                fn(vol);
                ok = true;
                vol->Release();
            }
            dev->Release();
        }
        en->Release();
    }
    if (needUninit) CoUninitialize();
    return ok;
}

static void ReadSystemVolume() {
    WithEndpointVolume([](IAudioEndpointVolume* vol) {
        float level = 0.0f;
        BOOL muted = FALSE;
        if (SUCCEEDED(vol->GetMasterVolumeLevelScalar(&level))) {
            g_volumeScalar.store(std::clamp(level, 0.0f, 1.0f));
        }
        if (SUCCEEDED(vol->GetMute(&muted))) {
            g_volumeMuted.store(muted != FALSE);
        }
    });
}

static void SetSystemVolume(float level) {
    float clamped = std::clamp(level, 0.0f, 1.0f);
    g_volumeScalar.store(clamped);
    WithEndpointVolume([clamped](IAudioEndpointVolume* vol) {
        vol->SetMasterVolumeLevelScalar(clamped, nullptr);
        if (clamped > 0.005f) {
            BOOL muted = FALSE;
            if (SUCCEEDED(vol->GetMute(&muted)) && muted) {
                vol->SetMute(FALSE, nullptr);
                g_volumeMuted.store(false);
            }
        }
    });
}

static void ToggleSystemMute() {
    WithEndpointVolume([](IAudioEndpointVolume* vol) {
        BOOL muted = FALSE;
        if (SUCCEEDED(vol->GetMute(&muted))) {
            BOOL next = !muted;
            vol->SetMute(next, nullptr);
            g_volumeMuted.store(next != FALSE);
        }
    });
}

static void AdjustSystemVolume(float delta) {
    ReadSystemVolume();
    SetSystemVolume(g_volumeScalar.load() + delta);
}

// ---------------------------------------------------------------------------
// Settings, theme, system font, Acrylic blur
// ---------------------------------------------------------------------------
static void LoadSettings() {
    PCWSTR pos = Wh_GetStringSetting(L"position");
    g_settings.alignRight = (pos && wcscmp(pos, L"right") == 0);
    Wh_FreeStringSetting(pos);

    int w = Wh_GetIntSetting(L"pillWidth");
    if (w < 140) w = 140;
    if (w > 340) w = 340;
    g_settings.pillWidth = w;
    g_pillW = w;

    g_settings.hideWhenIdle = Wh_GetIntSetting(L"hideWhenIdle") != 0;
}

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

    MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);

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

    DWORD a = alphaOverride;
    if (a == 0) {
        if (light) a = hovered ? 0x94 : 0x70;
        else a = hovered ? 0x7A : 0x56;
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
    data.Attrib = 19;
    data.pvData = &policy;
    data.cbData = sizeof(policy);
    if (!g_setWca(hwnd, &data)) {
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
    return !g_taskbarHwnd || !IsWindow(g_taskbarHwnd) || !IsWindowVisible(g_taskbarHwnd);
}

static std::wstring FormatTimeMs(int64_t ms) {
    if (ms < 0) ms = 0;
    int64_t totalSec = ms / 1000;
    int64_t h = totalSec / 3600;
    int64_t m = (totalSec % 3600) / 60;
    int64_t s = totalSec % 60;
    wchar_t buf[32];
    if (h > 0) swprintf_s(buf, L"%lld:%02lld:%02lld", h, m, s);
    else swprintf_s(buf, L"%lld:%02lld", m, s);
    return buf;
}

static std::wstring CleanAppName(const std::wstring& aumid) {
    if (aumid.empty()) return L"";
    std::wstring s = aumid;
    size_t bang = s.rfind(L'!');
    if (bang != std::wstring::npos && bang + 1 < s.size()) s = s.substr(bang + 1);
    size_t slash = s.rfind(L'\\');
    if (slash != std::wstring::npos && slash + 1 < s.size()) s = s.substr(slash + 1);
    size_t dot = s.rfind(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        std::wstring ext = s.substr(dot);
        if (ext == L".exe" || ext == L".EXE") s = s.substr(0, dot);
    }
    if (s.size() > 24) s = s.substr(0, 24);
    return s;
}

static std::wstring BuildSubtitle(const MediaState& st) {
    if (!st.hasSession) return L"Открой плеер";
    if (!st.artist.empty() && !st.album.empty()) return st.artist + L" - " + st.album;
    if (!st.artist.empty()) return st.artist;
    if (!st.album.empty()) return st.album;
    return st.sourceApp.empty() ? L"Воспроизведение" : st.sourceApp;
}

// ---------------------------------------------------------------------------
// Background WinRT SMTC watcher + WIC album art decoder
// ---------------------------------------------------------------------------
static bool DecodeImageBytesToBgra(const std::vector<uint8_t>& bytes,
                                   uint32_t& outW,
                                   uint32_t& outH,
                                   std::vector<uint8_t>& outBgra) {
    if (bytes.empty()) return false;

    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                __uuidof(IWICImagingFactory), reinterpret_cast<void**>(&wic))) ||
        !wic) {
        return false;
    }

    bool ok = false;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;

    do {
        if (FAILED(wic->CreateStream(&stream))) break;
        if (FAILED(stream->InitializeFromMemory(
                const_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size()))))
            break;
        if (FAILED(wic->CreateDecoderFromStream(
                stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)))
            break;
        if (FAILED(decoder->GetFrame(0, &frame))) break;

        UINT fw = 0, fh = 0;
        if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0) break;

        // Higher resolution for the full-width hero banner (up to 320px preserving aspect!)
        UINT targetW = 320;
        UINT targetH = std::max<UINT>(1, static_cast<UINT>(std::round(static_cast<double>(fh) * targetW / fw)));
        if (targetH > 320) {
            targetH = 320;
            targetW = std::max<UINT>(1, static_cast<UINT>(std::round(static_cast<double>(fw) * targetH / fh)));
        }

        if (FAILED(wic->CreateBitmapScaler(&scaler))) break;
        if (FAILED(scaler->Initialize(frame, targetW, targetH, WICBitmapInterpolationModeFant))) break;

        if (FAILED(wic->CreateFormatConverter(&conv))) break;
        if (FAILED(conv->Initialize(scaler, GUID_WICPixelFormat32bppPBGRA,
                                    WICBitmapDitherTypeNone, nullptr, 0.0,
                                    WICBitmapPaletteTypeCustom)))
            break;

        outW = targetW;
        outH = targetH;
        outBgra.resize(static_cast<size_t>(targetW) * targetH * 4);
        if (SUCCEEDED(conv->CopyPixels(nullptr, targetW * 4,
                                       static_cast<UINT>(outBgra.size()), outBgra.data()))) {
            ok = true;
        }
    } while (false);

    if (conv) conv->Release();
    if (scaler) scaler->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (stream) stream->Release();
    wic->Release();
    return ok;
}

static void SendMediaCommand(MediaCmd cmd, int64_t seekMs = 0) {
    g_pendingSeekMs.store(seekMs);
    g_pendingCmd.store(static_cast<int>(cmd));
    if (g_cmdEvent) SetEvent(g_cmdEvent);
}

static void MediaWorkerThread() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    GlobalSystemMediaTransportControlsSessionManager manager{nullptr};
    try {
        manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
    } catch (...) {
        manager = nullptr;
    }

    std::wstring lastTrackKey;
    uint64_t artRev = 0;
    std::vector<uint8_t> cachedArt;
    uint32_t cachedW = 0, cachedH = 0;
    std::wstring lastSentTitle, lastSentArtist, lastSentAlbum;
    bool lastSentHas = false, lastSentPlay = false, lastSentShuffle = false;
    int lastSentRepeat = -1;
    int64_t lastSentPos = -1, lastSentDur = -1;

    while (!g_stopFlag.load()) {
        try {
            // Keep cached system volume fresh
            ReadSystemVolume();

            if (!manager) {
                manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
            }

            if (manager) {
                auto session = manager.GetCurrentSession();

                int cmd = g_pendingCmd.exchange(CMD_NONE);
                if (cmd != CMD_NONE && session) {
                    try {
                        if (cmd == CMD_TOGGLE) session.TryTogglePlayPauseAsync().get();
                        else if (cmd == CMD_PREV) session.TrySkipPreviousAsync().get();
                        else if (cmd == CMD_NEXT) session.TrySkipNextAsync().get();
                        else if (cmd == CMD_SEEK) {
                            int64_t ms = g_pendingSeekMs.load();
                            winrt::Windows::Foundation::TimeSpan ts{std::chrono::milliseconds(ms)};
                            session.TryChangePlaybackPositionAsync(ts.count()).get();
                        } else if (cmd == CMD_SHUFFLE) {
                            auto info0 = session.GetPlaybackInfo();
                            bool cur = false;
                            if (info0 && info0.IsShuffleActive()) cur = info0.IsShuffleActive().Value();
                            session.TryChangeShuffleActiveAsync(!cur).get();
                        } else if (cmd == CMD_REPEAT) {
                            auto info0 = session.GetPlaybackInfo();
                            MediaPlaybackAutoRepeatMode next = MediaPlaybackAutoRepeatMode::List;
                            if (info0 && info0.AutoRepeatMode()) {
                                auto cur = info0.AutoRepeatMode().Value();
                                if (cur == MediaPlaybackAutoRepeatMode::None) next = MediaPlaybackAutoRepeatMode::List;
                                else if (cur == MediaPlaybackAutoRepeatMode::List) next = MediaPlaybackAutoRepeatMode::Track;
                                else next = MediaPlaybackAutoRepeatMode::None;
                            }
                            session.TryChangeAutoRepeatModeAsync(next).get();
                        }
                    } catch (...) {}
                }

                if (session) {
                    auto info = session.GetPlaybackInfo();
                    bool playing = info &&
                                   info.PlaybackStatus() ==
                                       GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    bool shuffle = false;
                    int repeat = 0;
                    if (info) {
                        if (info.IsShuffleActive()) shuffle = info.IsShuffleActive().Value();
                        if (info.AutoRepeatMode()) {
                            auto m = info.AutoRepeatMode().Value();
                            if (m == MediaPlaybackAutoRepeatMode::Track) repeat = 1;
                            else if (m == MediaPlaybackAutoRepeatMode::List) repeat = 2;
                        }
                    }

                    auto props = session.TryGetMediaPropertiesAsync().get();
                    std::wstring title = props ? std::wstring(props.Title().c_str()) : L"";
                    std::wstring artist = props ? std::wstring(props.Artist().c_str()) : L"";
                    std::wstring album = props ? std::wstring(props.AlbumTitle().c_str()) : L"";
                    std::wstring sourceApp = CleanAppName(std::wstring(session.SourceAppUserModelId().c_str()));
                    if (title.empty() && !artist.empty()) {
                        title = artist;
                        artist.clear();
                    }

                    int64_t posMs = 0, durMs = 0;
                    auto tl = session.GetTimelineProperties();
                    if (tl) {
                        auto durTicks = tl.EndTime().count() - tl.StartTime().count();
                        auto posTicks = tl.Position().count() - tl.StartTime().count();
                        durMs = std::max<int64_t>(0, durTicks / 10000);
                        posMs = std::max<int64_t>(0, posTicks / 10000);
                        if (playing) {
                            auto lastUp = tl.LastUpdatedTime();
                            auto now = winrt::clock::now();
                            if (now > lastUp) {
                                int64_t deltaMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastUp).count();
                                if (deltaMs > 0 && deltaMs < 600000) posMs += deltaMs;
                            }
                        }
                        if (durMs > 0 && posMs > durMs) posMs = durMs;
                    }

                    std::wstring trackKey = title + L"\x1F" + artist + L"\x1F" + album;
                    bool artChanged = false;
                    if (trackKey != lastTrackKey) {
                        lastTrackKey = trackKey;
                        cachedArt.clear();
                        cachedW = cachedH = 0;
                        artRev++;
                        artChanged = true;

                        if (props && props.Thumbnail()) {
                            try {
                                auto stream = props.Thumbnail().OpenReadAsync().get();
                                if (stream) {
                                    uint64_t sz = stream.Size();
                                    if (sz > 0 && sz <= 4 * 1024 * 1024) {
                                        DataReader reader(stream.GetInputStreamAt(0));
                                        uint32_t loaded = reader.LoadAsync(static_cast<uint32_t>(sz)).get();
                                        if (loaded > 0) {
                                            std::vector<uint8_t> raw(loaded);
                                            reader.ReadBytes(raw);
                                            DecodeImageBytesToBgra(raw, cachedW, cachedH, cachedArt);
                                        }
                                        reader.DetachStream();
                                        reader.Close();
                                    }
                                    stream.Close();
                                }
                            } catch (...) {}
                        }
                    }

                    bool changed = artChanged ||
                                   !lastSentHas ||
                                   playing != lastSentPlay ||
                                   shuffle != lastSentShuffle ||
                                   repeat != lastSentRepeat ||
                                   title != lastSentTitle ||
                                   artist != lastSentArtist ||
                                   album != lastSentAlbum ||
                                   std::abs(posMs - lastSentPos) >= 400 ||
                                   durMs != lastSentDur;

                    if (changed) {
                        EnterCriticalSection(&g_stateCs);
                        g_state.hasSession = !title.empty();
                        g_state.isPlaying = playing;
                        g_state.shuffleActive = shuffle;
                        g_state.repeatMode = repeat;
                        g_state.title = title;
                        g_state.artist = artist;
                        g_state.album = album;
                        g_state.sourceApp = sourceApp;
                        g_state.posMs = posMs;
                        g_state.durMs = durMs;
                        if (artChanged) {
                            g_state.artW = cachedW;
                            g_state.artH = cachedH;
                            g_state.artBgra = cachedArt;
                            g_state.artRevision = artRev;
                        }
                        LeaveCriticalSection(&g_stateCs);

                        lastSentHas = true;
                        lastSentPlay = playing;
                        lastSentShuffle = shuffle;
                        lastSentRepeat = repeat;
                        lastSentTitle = title;
                        lastSentArtist = artist;
                        lastSentAlbum = album;
                        lastSentPos = posMs;
                        lastSentDur = durMs;

                        HWND h = g_pillHwnd;
                        if (h && IsWindow(h)) PostMessageW(h, WM_APP_MEDIA_UPDATE, 0, 0);
                    }
                } else if (lastSentHas || !lastTrackKey.empty()) {
                    lastTrackKey.clear();
                    cachedArt.clear();
                    cachedW = cachedH = 0;
                    artRev++;
                    EnterCriticalSection(&g_stateCs);
                    g_state = MediaState{};
                    g_state.artRevision = artRev;
                    LeaveCriticalSection(&g_stateCs);

                    lastSentHas = false;
                    lastSentPlay = false;
                    lastSentShuffle = false;
                    lastSentRepeat = -1;
                    lastSentTitle.clear();
                    lastSentArtist.clear();
                    lastSentAlbum.clear();
                    lastSentPos = -1;
                    lastSentDur = -1;

                    HWND h = g_pillHwnd;
                    if (h && IsWindow(h)) PostMessageW(h, WM_APP_MEDIA_UPDATE, 0, 0);
                }
            }
        } catch (...) {}

        if (g_cmdEvent) WaitForSingleObject(g_cmdEvent, 650);
        else Sleep(650);
    }

    winrt::uninit_apartment();
    g_workerDone.store(true);
}

// ---------------------------------------------------------------------------
// Direct2D / DirectWrite drawing helpers
// ---------------------------------------------------------------------------
static bool EnsureD2DFactories() {
    if (!g_d2dFactory) {
        if (FAILED(D2D1CreateFactory(
                D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory),
                nullptr, reinterpret_cast<void**>(&g_d2dFactory)))) {
            return false;
        }
    }
    if (!g_dwriteFactory) {
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(&g_dwriteFactory)))) {
            return false;
        }
    }
    return true;
}

static ID2D1HwndRenderTarget* EnsureRenderTarget(HWND hwnd, ID2D1HwndRenderTarget*& rt,
                                                 ID2D1Bitmap*& artBmp, uint64_t& artRevCache) {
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
        if (artBmp) {
            artBmp->Release();
            artBmp = nullptr;
        }
        artRevCache = 0;
    } else {
        D2D1_SIZE_U cur = rt->GetPixelSize();
        if (cur.width != w || cur.height != h) {
            rt->Resize(D2D1::SizeU(w, h));
        }
    }
    return rt;
}

static void SyncArtBitmap(ID2D1HwndRenderTarget* rt, ID2D1Bitmap*& bmp, uint64_t& revCache,
                          const MediaState& st) {
    if (revCache == st.artRevision) return;
    revCache = st.artRevision;
    if (bmp) {
        bmp->Release();
        bmp = nullptr;
    }
    if (st.artW > 0 && st.artH > 0 && !st.artBgra.empty()) {
        D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        rt->CreateBitmap(D2D1::SizeU(st.artW, st.artH), st.artBgra.data(),
                         st.artW * 4, props, &bmp);
    }
}

static void DrawBitmapCover(ID2D1HwndRenderTarget* rt, ID2D1Bitmap* bmp, D2D1_RECT_F dst, float alpha) {
    D2D1_SIZE_F src = bmp->GetSize();
    float dstW = dst.right - dst.left;
    float dstH = dst.bottom - dst.top;
    if (src.width <= 0 || src.height <= 0 || dstW <= 0 || dstH <= 0) return;

    float srcAspect = src.width / src.height;
    float dstAspect = dstW / dstH;
    D2D1_RECT_F crop = D2D1::RectF(0, 0, src.width, src.height);
    if (srcAspect > dstAspect) {
        float cropW = src.height * dstAspect;
        crop.left = (src.width - cropW) * 0.5f;
        crop.right = crop.left + cropW;
    } else {
        float cropH = src.width / dstAspect;
        crop.top = (src.height - cropH) * 0.5f;
        crop.bottom = crop.top + cropH;
    }
    rt->DrawBitmap(bmp, dst, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, crop);
}

static void DrawVinylDisc(ID2D1HwndRenderTarget* rt, float cx, float cy, float rOuter,
                          bool goldLabel, float holeBgRgb, float angle, float alpha) {
    ID2D1SolidColorBrush* br = nullptr;
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.08f, 0.09f, alpha), &br)) || !br) return;

    // Black disc
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rOuter, rOuter), br);

    // Subtle concentric grooves
    br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f * alpha));
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rOuter * 0.84f, rOuter * 0.84f), br, 0.8f);
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rOuter * 0.68f, rOuter * 0.68f), br, 0.7f);
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rOuter * 0.53f, rOuter * 0.53f), br, 0.6f);

    // Subtle sheen arc
    D2D1_MATRIX_3X2_F prev;
    rt->GetTransform(&prev);
    rt->SetTransform(D2D1::Matrix3x2F::Rotation(angle, D2D1::Point2F(cx, cy)) * prev);
    br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * alpha));
    rt->DrawLine(D2D1::Point2F(cx - rOuter * 0.72f, cy - rOuter * 0.30f),
                 D2D1::Point2F(cx - rOuter * 0.36f, cy - rOuter * 0.65f), br, 1.1f);
    rt->DrawLine(D2D1::Point2F(cx + rOuter * 0.36f, cy + rOuter * 0.65f),
                 D2D1::Point2F(cx + rOuter * 0.72f, cy + rOuter * 0.30f), br, 1.1f);
    rt->SetTransform(&prev);

    // Center label (gold/cream or silver/gray)
    if (goldLabel) br->SetColor(D2D1::ColorF(0.86f, 0.78f, 0.55f, alpha));
    else br->SetColor(D2D1::ColorF(0.82f, 0.83f, 0.85f, alpha));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rOuter * 0.39f, rOuter * 0.39f), br);

    // Spindle hole
    br->SetColor(D2D1::ColorF(holeBgRgb, holeBgRgb, holeBgRgb, alpha));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rOuter * 0.085f, rOuter * 0.085f), br);

    br->Release();
}

static void DrawRoundedAlbumOrVinyl(ID2D1HwndRenderTarget* rt, ID2D1Bitmap* artBmp,
                                    float x, float y, float size, float radius, float alpha = 1.0f) {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x, y, x + size, y + size), radius, radius);
    if (artBmp && g_d2dFactory) {
        ID2D1RoundedRectangleGeometry* clip = nullptr;
        if (SUCCEEDED(g_d2dFactory->CreateRoundedRectangleGeometry(rr, &clip)) && clip) {
            ID2D1Layer* layer = nullptr;
            if (SUCCEEDED(rt->CreateLayer(nullptr, &layer)) && layer) {
                rt->PushLayer(D2D1::LayerParameters(
                                  D2D1::RectF(x, y, x + size, y + size), clip,
                                  D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), alpha),
                              layer);
                DrawBitmapCover(rt, artBmp, D2D1::RectF(x, y, x + size, y + size), 1.0f);
                rt->PopLayer();
                layer->Release();
            }
            clip->Release();
        }
        return;
    }

    ID2D1SolidColorBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.96f, 0.98f, alpha), &br)) && br) {
        rt->FillRoundedRectangle(rr, br);
        br->Release();
    }
    DrawVinylDisc(rt, x + size * 0.5f, y + size * 0.5f, size * 0.41f, true, 0.95f, g_vinylAngle, alpha);
}

static void DrawWaveform5(ID2D1RenderTarget* rt, float rightX, float centerY,
                          bool light, float level, float phase) {
    static const float baseH[5] = {5.5f, 14.5f, 10.0f, 14.5f, 5.5f};
    static const float minH[5]  = {4.0f,  8.0f,  6.0f,  8.0f, 4.0f};
    static const float freq[5]  = {1.7f,  2.3f,  2.9f,  2.1f, 1.5f};
    static const float off[5]   = {0.0f,  1.4f,  2.7f,  4.0f, 5.1f};

    float barW = 2.6f;
    float gap = 2.1f;
    float startX = rightX - (5.0f * barW + 4.0f * gap);

    D2D1_COLOR_F col = light
                           ? D2D1::ColorF(30.0f / 255.0f, 32.0f / 255.0f, 38.0f / 255.0f, 0.85f)
                           : D2D1::ColorF(230.0f / 255.0f, 232.0f / 255.0f, 236.0f / 255.0f, 0.88f);
    ID2D1SolidColorBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(col, &br)) && br) {
        for (int i = 0; i < 5; i++) {
            float wave = 0.5f + 0.5f * std::sin(phase * freq[i] + off[i]);
            float activeH = minH[i] + (baseH[i] + 2.5f - minH[i]) * wave;
            float idleH = baseH[i] * 0.55f;
            float h = idleH + (activeH - idleH) * level;
            float bx = startX + i * (barW + gap);
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(bx, centerY - h * 0.5f, bx + barW, centerY + h * 0.5f),
                                  barW * 0.5f, barW * 0.5f),
                br);
        }
        br->Release();
    }
}

static void SetTrimmingEllipsis(IDWriteTextFormat* fmt) {
    if (!g_dwriteFactory || !fmt) return;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    IDWriteInlineObject* ellipsis = nullptr;
    if (SUCCEEDED(g_dwriteFactory->CreateEllipsisTrimmingSign(fmt, &ellipsis)) && ellipsis) {
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        fmt->SetTrimming(&trimming, ellipsis);
        ellipsis->Release();
    }
}

// ---------------------------------------------------------------------------
// Taskbar pill rendering
// ---------------------------------------------------------------------------
static void RenderPillOnUI(HWND hwnd) {
    ID2D1HwndRenderTarget* rt = EnsureRenderTarget(hwnd, g_pillRt, g_pillArtBmp, g_pillArtRev);
    if (!rt) return;

    MediaState st;
    EnterCriticalSection(&g_stateCs);
    st = g_state;
    LeaveCriticalSection(&g_stateCs);
    SyncArtBitmap(rt, g_pillArtBmp, g_pillArtRev, st);

    D2D1_SIZE_F sz = rt->GetSize();
    bool light = IsLightTaskbar();
    SystemFontInfo fi = GetSystemTaskbarFont();

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0.0f));

    D2D1_COLOR_F borderCol = g_hovered
                                 ? (light ? D2D1::ColorF(0, 0, 0, 0.16f) : D2D1::ColorF(1, 1, 1, 0.22f))
                                 : (light ? D2D1::ColorF(0, 0, 0, 0.10f) : D2D1::ColorF(1, 1, 1, 0.13f));
    ID2D1SolidColorBrush* br = nullptr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(borderCol, &br)) && br) {
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, sz.width - 0.5f, sz.height - 0.5f), 8.0f, 8.0f),
            br, 1.0f);
        br->Release();
    }

    DrawRoundedAlbumOrVinyl(rt, g_pillArtBmp, 5.0f, (sz.height - 22.0f) * 0.5f, 22.0f, 5.0f, 1.0f);
    DrawWaveform5(rt, sz.width - 9.0f, sz.height * 0.5f, light, g_waveLevel, g_wavePhase);

    std::wstring line1 = st.hasSession ? st.title : L"Ничего не играет";
    std::wstring line2 = BuildSubtitle(st);

    float textL = 34.0f;
    float textR = sz.width - 36.0f;
    if (textR > textL + 10.0f) {
        IDWriteTextFormat* fTitle = nullptr;
        IDWriteTextFormat* fArtist = nullptr;
        g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          fi.sizeDip - 0.5f, L"", &fTitle);
        g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          fi.sizeDip - 2.0f, L"", &fArtist);
        if (fTitle) SetTrimmingEllipsis(fTitle);
        if (fArtist) SetTrimmingEllipsis(fArtist);

        D2D1_COLOR_F fgCol = light
                                 ? D2D1::ColorF(24.0f / 255.0f, 24.0f / 255.0f, 27.0f / 255.0f, 0.96f)
                                 : D2D1::ColorF(244.0f / 255.0f, 245.0f / 255.0f, 247.0f / 255.0f, 0.96f);
        D2D1_COLOR_F muCol = light
                                 ? D2D1::ColorF(95.0f / 255.0f, 99.0f / 255.0f, 104.0f / 255.0f, 0.90f)
                                 : D2D1::ColorF(176.0f / 255.0f, 181.0f / 255.0f, 189.0f / 255.0f, 0.88f);

        ID2D1SolidColorBrush* fgBr = nullptr;
        ID2D1SolidColorBrush* muBr = nullptr;
        rt->CreateSolidColorBrush(fgCol, &fgBr);
        rt->CreateSolidColorBrush(muCol, &muBr);

        if (fTitle && fgBr) {
            rt->DrawTextW(line1.c_str(), static_cast<UINT32>(line1.size()),
                          fTitle, D2D1::RectF(textL, 3.0f, textR, 18.0f), fgBr,
                          D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (fArtist && muBr) {
            rt->DrawTextW(line2.c_str(), static_cast<UINT32>(line2.size()),
                          fArtist, D2D1::RectF(textL, 16.5f, textR, 30.0f), muBr,
                          D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (fgBr) fgBr->Release();
        if (muBr) muBr->Release();
        if (fTitle) fTitle->Release();
        if (fArtist) fArtist->Release();
    }

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        rt->Release();
        g_pillRt = nullptr;
        if (g_pillArtBmp) { g_pillArtBmp->Release(); g_pillArtBmp = nullptr; }
        g_pillArtRev = 0;
    }
}

// ---------------------------------------------------------------------------
// Custom flyout card rendering (matching user's uploaded mockup!)
// ---------------------------------------------------------------------------
static void DrawArrowHead(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br,
                          D2D1_POINT_2F tip, D2D1_POINT_2F p1, D2D1_POINT_2F p2, float sw) {
    rt->DrawLine(p1, tip, br, sw);
    rt->DrawLine(p2, tip, br, sw);
}

static void DrawShuffleIcon(ID2D1RenderTarget* rt, float cx, float cy, ID2D1SolidColorBrush* br) {
    // Two vertical opposing arrows (⇅) matching the user's mockup
    rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 8.0f), D2D1::Point2F(cx - 4.0f, cy + 8.0f), br, 1.8f);
    DrawArrowHead(rt, br, D2D1::Point2F(cx - 4.0f, cy + 8.5f),
                  D2D1::Point2F(cx - 7.8f, cy + 4.5f), D2D1::Point2F(cx - 0.2f, cy + 4.5f), 1.7f);
    rt->DrawLine(D2D1::Point2F(cx + 4.0f, cy + 8.0f), D2D1::Point2F(cx + 4.0f, cy - 8.0f), br, 1.8f);
    DrawArrowHead(rt, br, D2D1::Point2F(cx + 4.0f, cy - 8.5f),
                  D2D1::Point2F(cx + 0.2f, cy - 4.5f), D2D1::Point2F(cx + 7.8f, cy - 4.5f), 1.7f);
}

static void DrawRepeatIcon(ID2D1RenderTarget* rt, float cx, float cy, int mode,
                           ID2D1SolidColorBrush* br) {
    float r = 7.5f;
    // Top & bottom curved arcs
    ID2D1PathGeometry* g = nullptr;
    if (SUCCEEDED(g_d2dFactory->CreatePathGeometry(&g)) && g) {
        ID2D1GeometrySink* s = nullptr;
        if (SUCCEEDED(g->Open(&s)) && s) {
            s->BeginFigure(D2D1::Point2F(cx - r, cy - 1.5f), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + r - 1.5f, cy - 3.5f),
                                       D2D1::SizeF(r, r), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                       D2D1_ARC_SIZE_SMALL));
            s->EndFigure(D2D1_FIGURE_END_OPEN);

            s->BeginFigure(D2D1::Point2F(cx + r, cy + 1.5f), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx - r + 1.5f, cy + 3.5f),
                                       D2D1::SizeF(r, r), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                       D2D1_ARC_SIZE_SMALL));
            s->EndFigure(D2D1_FIGURE_END_OPEN);
            s->Close();
            s->Release();
        }
        rt->DrawGeometry(g, br, 1.8f);
        g->Release();
    }
    DrawArrowHead(rt, br, D2D1::Point2F(cx + r - 1.0f, cy - 3.2f),
                  D2D1::Point2F(cx + r - 5.2f, cy - 3.6f), D2D1::Point2F(cx + r - 1.4f, cy - 7.4f), 1.6f);
    DrawArrowHead(rt, br, D2D1::Point2F(cx - r + 1.0f, cy + 3.2f),
                  D2D1::Point2F(cx - r + 5.2f, cy + 3.6f), D2D1::Point2F(cx - r + 1.4f, cy + 7.4f), 1.6f);

    if (mode == 1) { // Tiny dot inside for Repeat Track
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.8f, 1.8f), br);
    }
}

static void DrawDoubleChevron(ID2D1RenderTarget* rt, float cx, float cy, bool right,
                              ID2D1SolidColorBrush* br) {
    float dir = right ? 1.0f : -1.0f;
    for (int i = 0; i < 2; i++) {
        float ox = (i == 0 ? -3.0f : 2.5f) * dir;
        rt->DrawLine(D2D1::Point2F(cx + ox - 2.6f * dir, cy - 4.4f),
                     D2D1::Point2F(cx + ox + 1.8f * dir, cy), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx + ox - 2.6f * dir, cy + 4.4f),
                     D2D1::Point2F(cx + ox + 1.8f * dir, cy), br, 1.8f);
    }
}

static void DrawSpeakerMini(ID2D1RenderTarget* rt, float cx, float cy, bool muted, float level,
                            ID2D1SolidColorBrush* br) {
    ID2D1PathGeometry* g = nullptr;
    if (SUCCEEDED(g_d2dFactory->CreatePathGeometry(&g)) && g) {
        ID2D1GeometrySink* s = nullptr;
        if (SUCCEEDED(g->Open(&s)) && s) {
            s->BeginFigure(D2D1::Point2F(cx - 5.0f, cy - 2.0f), D2D1_FIGURE_BEGIN_FILLED);
            s->AddLine(D2D1::Point2F(cx - 2.6f, cy - 2.0f));
            s->AddLine(D2D1::Point2F(cx + 0.6f, cy - 4.8f));
            s->AddLine(D2D1::Point2F(cx + 0.6f, cy + 4.8f));
            s->AddLine(D2D1::Point2F(cx - 2.6f, cy + 2.0f));
            s->AddLine(D2D1::Point2F(cx - 5.0f, cy + 2.0f));
            s->EndFigure(D2D1_FIGURE_END_CLOSED);
            s->Close();
            s->Release();
        }
        rt->FillGeometry(g, br);
        g->Release();
    }
    if (muted || level <= 0.005f) {
        rt->DrawLine(D2D1::Point2F(cx + 2.4f, cy - 2.6f), D2D1::Point2F(cx + 6.4f, cy + 2.6f), br, 1.2f);
        rt->DrawLine(D2D1::Point2F(cx + 6.4f, cy - 2.6f), D2D1::Point2F(cx + 2.4f, cy + 2.6f), br, 1.2f);
    } else {
        rt->DrawLine(D2D1::Point2F(cx + 2.6f, cy - 2.0f), D2D1::Point2F(cx + 3.4f, cy), br, 1.1f);
        rt->DrawLine(D2D1::Point2F(cx + 3.4f, cy), D2D1::Point2F(cx + 2.6f, cy + 2.0f), br, 1.1f);
        if (level > 0.45f) {
            rt->DrawLine(D2D1::Point2F(cx + 4.9f, cy - 3.6f), D2D1::Point2F(cx + 6.0f, cy), br, 1.1f);
            rt->DrawLine(D2D1::Point2F(cx + 6.0f, cy), D2D1::Point2F(cx + 4.9f, cy + 3.6f), br, 1.1f);
        }
    }
}

static void RenderPopupOnUI(HWND hwnd) {
    ID2D1HwndRenderTarget* rt = EnsureRenderTarget(hwnd, g_popupRt, g_popupArtBmp, g_popupArtRev);
    if (!rt) return;

    MediaState st;
    EnterCriticalSection(&g_stateCs);
    st = g_state;
    LeaveCriticalSection(&g_stateCs);
    SyncArtBitmap(rt, g_popupArtBmp, g_popupArtRev, st);

    D2D1_SIZE_F sz = rt->GetSize();
    bool light = IsLightTaskbar();
    float a = g_popupContentAlpha;
    SystemFontInfo fi = GetSystemTaskbarFont();

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0.0f));

    // 1. Top hero banner (album cover or zoomed vinyl on white rounded top banner)
    D2D1_RECT_F heroRc = D2D1::RectF(0.0f, 0.0f, sz.width, kHeroH);
    ID2D1PathGeometry* heroClip = nullptr;
    if (SUCCEEDED(g_d2dFactory->CreatePathGeometry(&heroClip)) && heroClip) {
        ID2D1GeometrySink* s = nullptr;
        if (SUCCEEDED(heroClip->Open(&s)) && s) {
            float rad = 8.0f;
            s->BeginFigure(D2D1::Point2F(0.0f, kHeroH), D2D1_FIGURE_BEGIN_FILLED);
            s->AddLine(D2D1::Point2F(0.0f, rad));
            s->AddArc(D2D1::ArcSegment(D2D1::Point2F(rad, 0.0f), D2D1::SizeF(rad, rad), 0,
                                       D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            s->AddLine(D2D1::Point2F(sz.width - rad, 0.0f));
            s->AddArc(D2D1::ArcSegment(D2D1::Point2F(sz.width, rad), D2D1::SizeF(rad, rad), 0,
                                       D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            s->AddLine(D2D1::Point2F(sz.width, kHeroH));
            s->EndFigure(D2D1_FIGURE_END_CLOSED);
            s->Close();
            s->Release();
        }

        ID2D1Layer* layer = nullptr;
        if (SUCCEEDED(rt->CreateLayer(nullptr, &layer)) && layer) {
            rt->PushLayer(D2D1::LayerParameters(heroRc, heroClip,
                                                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                D2D1::IdentityMatrix(), a),
                          layer);
            if (g_popupArtBmp) {
                DrawBitmapCover(rt, g_popupArtBmp, heroRc, 1.0f);
            } else {
                ID2D1SolidColorBrush* wb = nullptr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 0.99f, 1.0f), &wb)) && wb) {
                    rt->FillRectangle(heroRc, wb);
                    wb->Release();
                }
                // Zoomed vinyl disc cropped nicely inside the top banner (exact mockup look!)
                DrawVinylDisc(rt, sz.width * 0.5f, kHeroH * 0.50f, 76.0f, true, 0.98f, g_vinylAngle, 1.0f);
            }
            rt->PopLayer();
            layer->Release();
        }
        heroClip->Release();
    }

    ID2D1SolidColorBrush* br = nullptr;
    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, a), &br);

    // Subtle glass outer rim around the whole card
    if (br) {
        br->SetColor(light ? D2D1::ColorF(0, 0, 0, 0.14f * a) : D2D1::ColorF(1, 1, 1, 0.16f * a));
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, sz.width - 0.5f, sz.height - 0.5f), 8.0f, 8.0f),
            br, 1.0f);
    }

    IDWriteTextFormat* fTitle = nullptr;
    IDWriteTextFormat* fSub = nullptr;
    IDWriteTextFormat* fCard = nullptr;
    IDWriteTextFormat* fSmall = nullptr;
    g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                      fi.sizeDip + 3.0f, L"", &fTitle);
    g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                      fi.sizeDip, L"", &fSub);
    g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                      fi.sizeDip - 0.2f, L"", &fCard);
    g_dwriteFactory->CreateTextFormat(fi.family.c_str(), nullptr, fi.weight,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                      fi.sizeDip - 1.2f, L"", &fSmall);
    if (fTitle) { SetTrimmingEllipsis(fTitle); fTitle->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER); }
    if (fSub) { SetTrimmingEllipsis(fSub); fSub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER); }
    if (fCard) SetTrimmingEllipsis(fCard);
    if (fSmall) SetTrimmingEllipsis(fSmall);

    D2D1_COLOR_F fgCol = light
                             ? D2D1::ColorF(24.0f / 255.0f, 24.0f / 255.0f, 27.0f / 255.0f, 0.96f * a)
                             : D2D1::ColorF(244.0f / 255.0f, 245.0f / 255.0f, 247.0f / 255.0f, 0.96f * a);
    D2D1_COLOR_F muCol = light
                             ? D2D1::ColorF(95.0f / 255.0f, 99.0f / 255.0f, 104.0f / 255.0f, 0.88f * a)
                             : D2D1::ColorF(182.0f / 255.0f, 186.0f / 255.0f, 192.0f / 255.0f, 0.88f * a);

    // 2. Centered Track Title & Artist - Album
    if (br) {
        std::wstring title = st.hasSession ? st.title : L"Ничего не играет";
        std::wstring sub = BuildSubtitle(st);
        br->SetColor(fgCol);
        if (fTitle) {
            rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()),
                          fTitle, D2D1::RectF(16.0f, 98.0f, sz.width - 16.0f, 121.0f), br);
        }
        br->SetColor(light ? D2D1::ColorF(0.28f, 0.30f, 0.33f, a) : D2D1::ColorF(0.86f, 0.87f, 0.89f, a));
        if (fSub) {
            rt->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()),
                          fSub, D2D1::RectF(16.0f, 120.0f, sz.width - 16.0f, 139.0f), br);
        }
    }

    // 3. 3-button transport row: Prev «, Play/Pause, Next »
    if (br) {
        float midX = sz.width * 0.5f;
        float xs[3] = {midX - 46.0f, midX, midX + 46.0f};
        for (int i = 0; i < 3; i++) {
            int id = i + 2; // 2=prev, 3=play, 4=next
            bool hov = (g_popupHover == id);
            if (hov) {
                br->SetColor(light ? D2D1::ColorF(0, 0, 0, 0.10f * a) : D2D1::ColorF(1, 1, 1, 0.12f * a));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(xs[i], kCtrlY), id == 3 ? 17.0f : 14.0f, id == 3 ? 17.0f : 14.0f), br);
            }
            br->SetColor((hov || id == 3) ? fgCol : muCol);

            if (id == 2) {
                DrawDoubleChevron(rt, xs[i], kCtrlY, false, br);
            } else if (id == 3) {
                if (st.isPlaying) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(xs[i] - 5.5f, kCtrlY - 9.0f, xs[i] - 1.5f, kCtrlY + 9.0f), 1.2f, 1.2f), br);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(xs[i] + 1.5f, kCtrlY - 9.0f, xs[i] + 5.5f, kCtrlY + 9.0f), 1.2f, 1.2f), br);
                } else {
                    ID2D1PathGeometry* tri = nullptr;
                    if (SUCCEEDED(g_d2dFactory->CreatePathGeometry(&tri)) && tri) {
                        ID2D1GeometrySink* s = nullptr;
                        if (SUCCEEDED(tri->Open(&s)) && s) {
                            s->BeginFigure(D2D1::Point2F(xs[i] - 7.0f, kCtrlY - 9.5f), D2D1_FIGURE_BEGIN_FILLED);
                            s->AddLine(D2D1::Point2F(xs[i] + 9.5f, kCtrlY));
                            s->AddLine(D2D1::Point2F(xs[i] - 7.0f, kCtrlY + 9.5f));
                            s->EndFigure(D2D1_FIGURE_END_CLOSED);
                            s->Close();
                            s->Release();
                        }
                        rt->FillGeometry(tri, br);
                        tri->Release();
                    }
                }
            } else if (id == 4) {
                DrawDoubleChevron(rt, xs[i], kCtrlY, true, br);
            }
        }

        // 5. Seek progress bar + "-remaining" & total duration
        float sx = 32.0f, sw = sz.width - 64.0f, sh = 3.5f;
        br->SetColor(light ? D2D1::ColorF(0, 0, 0, 0.16f * a) : D2D1::ColorF(0.08f, 0.08f, 0.09f, 0.65f * a));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sx, kSeekY, sx + sw, kSeekY + sh), 1.75f, 1.75f), br);

        float frac = (st.durMs > 0) ? std::clamp(static_cast<float>(st.posMs) / static_cast<float>(st.durMs), 0.0f, 1.0f) : 0.0f;
        if (frac > 0.0f) {
            float fw = std::max(3.5f, sw * frac);
            br->SetColor(light ? D2D1::ColorF(0.15f, 0.16f, 0.18f, a) : D2D1::ColorF(0.97f, 0.98f, 0.99f, a));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sx, kSeekY, sx + fw, kSeekY + sh), 1.75f, 1.75f), br);
        }

        if (fSmall) {
            br->SetColor(muCol);
            std::wstring remStr = st.durMs > 0 ? (L"-" + FormatTimeMs(st.durMs - st.posMs)) : FormatTimeMs(st.posMs);
            std::wstring totStr = FormatTimeMs(st.durMs);
            fSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            rt->DrawTextW(remStr.c_str(), static_cast<UINT32>(remStr.size()),
                          fSmall, D2D1::RectF(sx - 4.0f, kSeekY + 6.0f, sx + 70.0f, kSeekY + 21.0f), br);
            fSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            rt->DrawTextW(totStr.c_str(), static_cast<UINT32>(totStr.size()),
                          fSmall, D2D1::RectF(sx + sw - 70.0f, kSeekY + 6.0f, sx + sw + 4.0f, kSeekY + 21.0f), br);
        }

        // 6. Bottom centered slim volume bar + clickable mini speaker icon
        float volLevel = g_volumeMuted.load() ? 0.0f : g_volumeScalar.load();
        float vx = (sz.width - kVolW) * 0.5f + 8.0f;
        float vh = 3.5f;
        float spkX = vx - 14.0f;
        br->SetColor((g_popupHover == 7) ? fgCol : muCol);
        DrawSpeakerMini(rt, spkX, kVolY + vh * 0.5f, g_volumeMuted.load(), g_volumeScalar.load(), br);

        br->SetColor(light ? D2D1::ColorF(0, 0, 0, 0.16f * a) : D2D1::ColorF(0.08f, 0.08f, 0.09f, 0.65f * a));
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(vx, kVolY, vx + kVolW, kVolY + vh), 1.75f, 1.75f), br);
        if (volLevel > 0.0f) {
            float vfw = std::max(3.5f, kVolW * volLevel);
            br->SetColor(light ? D2D1::ColorF(0.15f, 0.16f, 0.18f, a) : D2D1::ColorF(0.97f, 0.98f, 0.99f, a));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(vx, kVolY, vx + vfw, kVolY + vh), 1.75f, 1.75f), br);
        }

        br->Release();
    }

    if (fTitle) fTitle->Release();
    if (fSub) fSub->Release();
    if (fCard) fCard->Release();
    if (fSmall) fSmall->Release();

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        rt->Release();
        g_popupRt = nullptr;
        if (g_popupArtBmp) { g_popupArtBmp->Release(); g_popupArtBmp = nullptr; }
        g_popupArtRev = 0;
    }
}

// ---------------------------------------------------------------------------
// Positioning, animation, hit-testing, and window procedures
// ---------------------------------------------------------------------------
static void UpdateAnimTimerState() {
    if (!g_pillHwnd || !IsWindow(g_pillHwnd)) return;
    bool playing = false;
    EnterCriticalSection(&g_stateCs);
    playing = g_state.hasSession && g_state.isPlaying;
    LeaveCriticalSection(&g_stateCs);

    bool needAnim = (g_pillVisible || (g_popupHwnd && IsWindow(g_popupHwnd))) && (playing || g_waveLevel > 0.02f);
    if (needAnim && !g_animTimerActive) {
        g_animTimerActive = true;
        SetTimer(g_pillHwnd, TIMER_ANIM, 33, nullptr);
    } else if (!needAnim && g_animTimerActive) {
        g_animTimerActive = false;
        KillTimer(g_pillHwnd, TIMER_ANIM);
    }
}

static void RepositionPillOnUI(bool force = false) {
    if (!g_pillHwnd || !g_taskbarHwnd || !IsWindow(g_pillHwnd) || !IsWindow(g_taskbarHwnd)) return;

    bool hasSession = false;
    EnterCriticalSection(&g_stateCs);
    hasSession = g_state.hasSession;
    LeaveCriticalSection(&g_stateCs);

    bool shouldShow = !IsFullscreenOrTaskbarHidden() && (!g_settings.hideWhenIdle || hasSession);

    RECT tbRect{};
    GetWindowRect(g_taskbarHwnd, &tbRect);
    int tbH = tbRect.bottom - tbRect.top;

    int x = tbRect.left + 10;
    int w = g_settings.pillWidth;

    if (g_settings.alignRight) {
        HWND quotaPill = FindWindowW(L"WH_AntigravityQuotaPill", nullptr);
        HWND notify = FindWindowExW(g_taskbarHwnd, nullptr, L"TrayNotifyWnd", nullptr);
        int anchorRight = tbRect.right - 210;
        if (quotaPill && IsWindowVisible(quotaPill)) {
            RECT qr{};
            GetWindowRect(quotaPill, &qr);
            anchorRight = qr.left - 8;
        } else if (notify) {
            RECT nr{};
            GetWindowRect(notify, &nr);
            anchorRight = nr.left - 8;
        }
        x = anchorRight - w;
    } else {
        HWND startBtn = FindWindowExW(g_taskbarHwnd, nullptr, L"Start", nullptr);
        if (startBtn) {
            RECT sr{};
            GetWindowRect(startBtn, &sr);
            int maxW = (sr.left - 10) - x;
            if (maxW < 120) shouldShow = false;
            else if (w > maxW) w = maxW;
        }
    }

    int y = tbRect.top + (tbH - g_pillH) / 2;

    if (shouldShow != g_pillVisible) {
        g_pillVisible = shouldShow;
        if (!shouldShow) {
            if (g_popupHwnd && IsWindow(g_popupHwnd)) StartPopupClose(g_popupHwnd);
            AnimateWindow(g_pillHwnd, 180, AW_SLIDE | AW_HIDE | AW_VER_NEGATIVE);
            UpdateAnimTimerState();
            return;
        } else {
            AnimateWindow(g_pillHwnd, 180, AW_SLIDE | AW_VER_POSITIVE);
            force = true;
        }
    }
    if (!shouldShow) return;

    g_pillW = w;
    if (force || x != g_lastX || y != g_lastY || w != g_lastW) {
        g_lastX = x;
        g_lastY = y;
        g_lastW = w;
        SetWindowPos(g_pillHwnd, HWND_TOPMOST, x, y, w, g_pillH,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        ApplyGlassBlur(g_pillHwnd, IsLightTaskbar(), g_hovered);
        InvalidateRect(g_pillHwnd, nullptr, FALSE);
    }
    UpdateAnimTimerState();
}

static int HitTestPopup(int x, int y) {
    // 3 transport buttons: 2=prev, 3=play, 4=next
    float midX = kPopupW * 0.5f;
    float xs[3] = {midX - 46.0f, midX, midX + 46.0f};
    for (int i = 0; i < 3; i++) {
        float dx = x - xs[i];
        float dy = y - kCtrlY;
        float r = (i == 1) ? 18.0f : 15.0f;
        if (dx * dx + dy * dy <= r * r) return i + 2;
    }
    // Speaker mute icon left of volume bar
    float vx = (kPopupW - kVolW) * 0.5f + 8.0f;
    if (x >= vx - 24.0f && x <= vx - 4.0f && y >= kVolY - 9.0f && y <= kVolY + 12.0f) return 7;
    return 0;
}

static bool InSeekBar(int x, int y) {
    return x >= 26 && x <= kPopupW - 26 && y >= kSeekY - 8 && y <= kSeekY + 12;
}

static bool InVolBar(int x, int y) {
    float vx = (kPopupW - kVolW) * 0.5f + 8.0f;
    return x >= vx - 4.0f && x <= vx + kVolW + 4.0f && y >= kVolY - 8.0f && y <= kVolY + 12.0f;
}

static void ApplySeekFromX(int mx) {
    int64_t dur = 0;
    EnterCriticalSection(&g_stateCs);
    dur = g_state.durMs;
    LeaveCriticalSection(&g_stateCs);
    if (dur <= 0) return;
    float frac = std::clamp(static_cast<float>(mx - 32.0f) / static_cast<float>(kPopupW - 64.0f), 0.0f, 1.0f);
    int64_t targetMs = static_cast<int64_t>(dur * frac);
    EnterCriticalSection(&g_stateCs);
    g_state.posMs = targetMs;
    LeaveCriticalSection(&g_stateCs);
    SendMediaCommand(CMD_SEEK, targetMs);
}

static void ApplyVolFromX(int mx) {
    float vx = (kPopupW - kVolW) * 0.5f + 8.0f;
    float frac = std::clamp((static_cast<float>(mx) - vx) / kVolW, 0.0f, 1.0f);
    SetSystemVolume(frac);
}

static void StartPopupClose(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || g_popupClosing) return;
    g_popupClosing = true;
    g_popupAnimStep = static_cast<int>(std::round(std::clamp(g_popupContentAlpha, 0.0f, 1.0f) * 9.0f));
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

        case WM_LBUTTONDOWN: {
            int mx = static_cast<short>(LOWORD(lParam));
            int my = static_cast<short>(HIWORD(lParam));
            if (InSeekBar(mx, my)) {
                g_draggingSeek = true;
                SetCapture(hwnd);
                ApplySeekFromX(mx);
                RenderPopupOnUI(hwnd);
                return 0;
            }
            if (InVolBar(mx, my)) {
                g_draggingVol = true;
                SetCapture(hwnd);
                ApplyVolFromX(mx);
                RenderPopupOnUI(hwnd);
                return 0;
            }
            break;
        }

        case WM_MOUSEMOVE: {
            int mx = static_cast<short>(LOWORD(lParam));
            int my = static_cast<short>(HIWORD(lParam));
            if (g_draggingSeek) {
                ApplySeekFromX(mx);
                RenderPopupOnUI(hwnd);
                return 0;
            }
            if (g_draggingVol) {
                ApplyVolFromX(mx);
                RenderPopupOnUI(hwnd);
                return 0;
            }
            int hit = HitTestPopup(mx, my);
            if (hit != g_popupHover) {
                g_popupHover = hit;
                RenderPopupOnUI(hwnd);
            }
            bool hand = (hit != 0) || InSeekBar(mx, my) || InVolBar(mx, my);
            SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
            return 0;
        }

        case WM_LBUTTONUP: {
            if (g_draggingSeek || g_draggingVol) {
                g_draggingSeek = false;
                g_draggingVol = false;
                ReleaseCapture();
                return 0;
            }
            int mx = static_cast<short>(LOWORD(lParam));
            int my = static_cast<short>(HIWORD(lParam));
            int hit = HitTestPopup(mx, my);
            if (hit == 1) SendMediaCommand(CMD_SHUFFLE);
            else if (hit == 2) SendMediaCommand(CMD_PREV);
            else if (hit == 3) SendMediaCommand(CMD_TOGGLE);
            else if (hit == 4 || hit == 6) SendMediaCommand(CMD_NEXT);
            else if (hit == 5) SendMediaCommand(CMD_REPEAT);
            else if (hit == 7) {
                ToggleSystemMute();
                RenderPopupOnUI(hwnd);
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            AdjustSystemVolume(delta > 0 ? 0.04f : -0.04f);
            RenderPopupOnUI(hwnd);
            return 0;
        }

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
                float t = std::clamp(static_cast<float>(g_popupAnimStep) / 9.0f, 0.0f, 1.0f);
                float eased = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
                g_popupContentAlpha = eased;
                int ny = g_popupStartY + static_cast<int>(std::round((g_popupTargetY - g_popupStartY) * eased));
                SetWindowPos(hwnd, HWND_TOPMOST, g_popupX, ny, kPopupW, kPopupH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                RenderPopupOnUI(hwnd);
                if (g_popupClosing && g_popupAnimStep == 0) { KillTimer(hwnd, TIMER_POPUP_ANIM); DestroyWindow(hwnd); }
                else if (!g_popupClosing && g_popupAnimStep == 9) KillTimer(hwnd, TIMER_POPUP_ANIM);
                return 0;
            }
            break;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_POPUP_ANIM);
            g_draggingSeek = false;
            g_draggingVol = false;
            if (g_popupArtBmp) { g_popupArtBmp->Release(); g_popupArtBmp = nullptr; }
            g_popupArtRev = 0;
            if (g_popupRt) { g_popupRt->Release(); g_popupRt = nullptr; }
            g_popupHover = 0;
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
    if (GetTickCount64() - g_popupClosedTick < 280) return;

    if (!g_popupClassRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PopupWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kMediaPopupClass;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            g_popupClassRegistered = true;
        }
    }

    ReadSystemVolume();

    RECT pr{}, tb{};
    GetWindowRect(g_pillHwnd, &pr);
    GetWindowRect(g_taskbarHwnd, &tb);

    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    g_popupX = g_settings.alignRight ? (pr.right - kPopupW) : pr.left;
    if (g_popupX < 8) g_popupX = 8;
    if (g_popupX + kPopupW > sw - 8) g_popupX = sw - kPopupW - 8;

    bool isTop = (tb.top < sh / 2);
    g_popupTargetY = isTop ? (tb.bottom + 8) : (tb.top - kPopupH - 8);
    g_popupStartY = isTop ? (g_popupTargetY - 6) : (g_popupTargetY + 6);

    g_popupHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kMediaPopupClass, L"Antigravity Media Player",
        WS_POPUP | WS_VISIBLE,
        g_popupX, g_popupStartY, kPopupW, kPopupH,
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
        UpdateAnimTimerState();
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

        case WM_MBUTTONUP:
            SendMediaCommand(CMD_TOGGLE);
            return 0;

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            AdjustSystemVolume(delta > 0 ? 0.04f : -0.04f);
            if (g_popupHwnd && IsWindow(g_popupHwnd)) RenderPopupOnUI(g_popupHwnd);
            return 0;
        }

        case WM_RBUTTONUP: {
            POINT pt{};
            GetCursorPos(&pt);
            bool playing = false;
            EnterCriticalSection(&g_stateCs);
            playing = g_state.isPlaying;
            LeaveCriticalSection(&g_stateCs);
            bool muted = g_volumeMuted.load();

            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, IDM_PLAY_PAUSE, playing ? L"Пауза" : L"Воспроизвести");
            AppendMenuW(menu, MF_STRING, IDM_PREV, L"Предыдущий трек");
            AppendMenuW(menu, MF_STRING, IDM_NEXT, L"Следующий трек");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, IDM_MUTE, muted ? L"Включить звук" : L"Выключить звук");
            int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(menu);
            if (cmd == IDM_PLAY_PAUSE) SendMediaCommand(CMD_TOGGLE);
            else if (cmd == IDM_PREV) SendMediaCommand(CMD_PREV);
            else if (cmd == IDM_NEXT) SendMediaCommand(CMD_NEXT);
            else if (cmd == IDM_MUTE) ToggleSystemMute();
            return 0;
        }

        case WM_APP_MEDIA_UPDATE:
            RepositionPillOnUI(false);
            if (g_pillVisible) RenderPillOnUI(hwnd);
            if (g_popupHwnd && IsWindow(g_popupHwnd)) RenderPopupOnUI(g_popupHwnd);
            UpdateAnimTimerState();
            return 0;

        case WM_SETTINGCHANGE:
            ApplyGlassBlur(hwnd, IsLightTaskbar(), g_hovered);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_TIMER:
            if (wParam == TIMER_POS) {
                RepositionPillOnUI(false);
            } else if (wParam == TIMER_ANIM) {
                bool playing = false;
                EnterCriticalSection(&g_stateCs);
                playing = g_state.hasSession && g_state.isPlaying;
                LeaveCriticalSection(&g_stateCs);

                float target = playing ? 1.0f : 0.0f;
                g_waveLevel += (target - g_waveLevel) * 0.22f;
                if (playing) {
                    g_wavePhase += 0.16f;
                    g_vinylAngle += 2.2f;
                    if (g_vinylAngle >= 360.0f) g_vinylAngle -= 360.0f;
                }
                if (g_pillVisible) RenderPillOnUI(hwnd);
                if (g_popupHwnd && IsWindow(g_popupHwnd) && !g_popupArtBmp && playing) {
                    RenderPopupOnUI(g_popupHwnd);
                }
                if (!playing && g_waveLevel <= 0.02f) {
                    g_waveLevel = 0.0f;
                    UpdateAnimTimerState();
                }
            }
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_POS);
            KillTimer(hwnd, TIMER_ANIM);
            g_animTimerActive = false;
            if (g_pillArtBmp) { g_pillArtBmp->Release(); g_pillArtBmp = nullptr; }
            g_pillArtRev = 0;
            if (g_pillRt) { g_pillRt->Release(); g_pillRt = nullptr; }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void WINAPI CreateOnUI(PVOID /*param*/) {
    if (g_stopFlag.load() || g_pillHwnd) return;
    EnsureD2DFactories();

    if (!g_classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PillWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        wc.lpszClassName = kMediaClass;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            g_classRegistered = true;
        }
    }

    g_lastX = g_lastY = g_lastW = -1;
    g_pillVisible = true;
    g_pillHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kMediaClass, L"Antigravity Media",
        WS_POPUP | WS_VISIBLE,
        0, 0, g_pillW, g_pillH,
        g_taskbarHwnd, nullptr, GetModuleHandleW(nullptr), nullptr);

    if (g_pillHwnd) {
        ApplyGlassBlur(g_pillHwnd, IsLightTaskbar(), false);
        RepositionPillOnUI(true);
        RenderPillOnUI(g_pillHwnd);
        SetTimer(g_pillHwnd, TIMER_POS, 500, nullptr);
        UpdateAnimTimerState();
    }
}

static void WINAPI DestroyOnUI(PVOID /*param*/) {
    if (g_popupHwnd && IsWindow(g_popupHwnd)) DestroyWindow(g_popupHwnd);
    g_popupHwnd = nullptr;
    if (g_popupClassRegistered) {
        UnregisterClassW(kMediaPopupClass, GetModuleHandleW(nullptr));
        g_popupClassRegistered = false;
    }
    if (g_pillHwnd && IsWindow(g_pillHwnd)) DestroyWindow(g_pillHwnd);
    g_pillHwnd = nullptr;
    if (g_classRegistered) {
        UnregisterClassW(kMediaClass, GetModuleHandleW(nullptr));
        g_classRegistered = false;
    }
    if (g_dwriteFactory) { g_dwriteFactory->Release(); g_dwriteFactory = nullptr; }
    if (g_d2dFactory) { g_d2dFactory->Release(); g_d2dFactory = nullptr; }
}

BOOL Wh_ModInit() {
    InitializeCriticalSection(&g_stateCs);
    LoadSettings();
    g_stopFlag.store(false);
    g_workerDone.store(false);
    g_cmdEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    std::thread(MediaWorkerThread).detach();
    std::thread([]() {
        for (int i = 0; i < 40 && !g_stopFlag.load(); i++) {
            HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (tray && IsWindow(tray)) {
                g_taskbarHwnd = tray;
                RunFromWindowThread(tray, CreateOnUI, nullptr);
                return;
            }
            Sleep(250);
        }
    }).detach();

    return TRUE;
}

void Wh_ModUninit() {
    g_stopFlag.store(true);
    if (g_cmdEvent) SetEvent(g_cmdEvent);
    if (g_taskbarHwnd && IsWindow(g_taskbarHwnd)) {
        RunFromWindowThread(g_taskbarHwnd, DestroyOnUI, nullptr);
    }
    for (int i = 0; i < 30 && !g_workerDone.load(); i++) {
        Sleep(50);
    }
    if (g_cmdEvent) { CloseHandle(g_cmdEvent); g_cmdEvent = nullptr; }
    g_taskbarHwnd = nullptr;
    DeleteCriticalSection(&g_stateCs);
}

static void WINAPI ApplySettingsOnUI(PVOID /*param*/) {
    g_lastX = g_lastY = g_lastW = -1;
    RepositionPillOnUI(true);
    if (g_pillHwnd && IsWindow(g_pillHwnd)) RenderPillOnUI(g_pillHwnd);
}

void Wh_ModSettingsChanged() {
    LoadSettings();
    if (g_taskbarHwnd && IsWindow(g_taskbarHwnd)) {
        RunFromWindowThread(g_taskbarHwnd, ApplySettingsOnUI, nullptr);
    }
}
