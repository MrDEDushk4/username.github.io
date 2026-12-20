// ==WindhawkMod==
// @id              fenix-server-monitor
// @name            Fenix Server Monitor
// @description     Fenix Roleplay Acrylic taskbar panel with Source RCON controls.
// @version         0.3.0
// @author          Fenix Roleplay
// @include         explorer.exe
// @compilerOptions -ld2d1 -ldwrite -ldwmapi -luser32 -lgdi32 -lws2_32
// ==/WindhawkMod==

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dwmapi.h>
#include <d2d1.h>
#include <dwrite.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ws2_32.lib")

static const wchar_t* kPillClass = L"WH_FenixServerPill";
static const wchar_t* kPopupClass = L"WH_FenixServerPopup";
static const wchar_t* kMediaClass = L"WH_AntigravityMediaPill";
static const wchar_t* kQuotaClass = L"WH_AntigravityQuotaPill";

static constexpr UINT WM_RCON_RESULT = WM_APP + 71;
static constexpr UINT WM_RCON_LOG = WM_APP + 72;
static constexpr UINT_PTR TIMER_POSITION = 1;
static constexpr UINT_PTR TIMER_ANIMATION = 2;
static constexpr UINT_PTR TIMER_AUTOHIDE = 3;
static constexpr int ID_HOST = 1001;
static constexpr int ID_PORT = 1002;
static constexpr int ID_PASSWORD = 1003;
static constexpr int ID_COMMAND = 1004;
static constexpr int ID_OUTPUT = 1005;
static constexpr int ID_TEST = 1006;
static constexpr int ID_EXECUTE = 1007;
static constexpr int ID_SAVE = 1008;
static constexpr int ID_LOAD = 1009;
static constexpr int ID_DISCONNECT = 1010;
static constexpr int ID_AUTOHIDE = 1011;

struct RconResult {
    bool success = false;
    std::wstring message;
    std::wstring players;
};

struct UiState {
    bool online = false;
    bool busy = false;
    std::wstring status = L"Ожидание подключения";
    std::wstring output = L"Введи RCON-пароль и нажми «Проверить подключение».";
    std::wstring command = L"";
    std::wstring host = L"212.22.85.14";
    std::wstring port = L"27000";
};

static HWND g_pill = nullptr;
static HWND g_popup = nullptr;
static HWND g_host = nullptr;
static HWND g_port = nullptr;
static HWND g_password = nullptr;
static HWND g_command = nullptr;
static HWND g_output = nullptr;
static HWND g_test = nullptr;
static HWND g_execute = nullptr;
static HWND g_save = nullptr;
static HWND g_load = nullptr;
static HWND g_disconnect = nullptr;
static HWND g_autohide = nullptr;
static HWND g_controller = nullptr;
static HANDLE g_uiThread = nullptr;
static std::atomic<bool> g_stopping{false};
static bool g_expanded = false;
static bool g_busy = false;
static bool g_online = false;
static bool g_autoHide = true;
static bool g_pillHidden = false;
static bool g_lightTaskbar = false;
static HBRUSH g_editBrush = nullptr;
static HFONT g_controlFont = nullptr;
static std::wstring g_players = L"-- / --";
static int g_animStep = 0;
static int g_popupX = 0;
static int g_popupY = 0;
static int g_popupTargetY = 0;
static int g_popupW = 430;
static int g_popupH = 500;
static ID2D1Factory* g_d2d = nullptr;
static IDWriteFactory* g_write = nullptr;
static ID2D1HwndRenderTarget* g_pillRt = nullptr;
static ID2D1HwndRenderTarget* g_popupRt = nullptr;
enum ACCENT_STATE { ACCENT_DISABLED=0, ACCENT_ENABLE_BLURBEHIND=3, ACCENT_ENABLE_ACRYLICBLURBEHIND=4 };
struct ACCENT_POLICY { ACCENT_STATE AccentState; DWORD AccentFlags; DWORD GradientColor; DWORD AnimationId; };
struct WINDOWCOMPOSITIONATTRIBDATA { DWORD Attrib; PVOID pvData; SIZE_T cbData; };
using SetWindowCompositionAttribute_t = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);
static SetWindowCompositionAttribute_t g_setWca = nullptr;

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_COLOR_NONE
#define DWMWA_COLOR_NONE 0xFFFFFFFE
#endif

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}
static std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}
static void PutInt(std::vector<char>& p, int32_t v) {
    uint32_t u = (uint32_t)v;
    for (int i=0;i<4;i++) p.push_back((char)((u>>(i*8))&255));
}
static bool SendAll(SOCKET s,const char* p,int n) {
    int done=0; while(done<n) { int r=send(s,p+done,n-done,0); if(r<=0)return false; done+=r; } return true;
}
static bool ReadAll(SOCKET s,char* p,int n) {
    int done=0; while(done<n) { int r=recv(s,p+done,n-done,0); if(r<=0)return false; done+=r; } return true;
}
struct Packet { int32_t id=0,type=0; std::string body; };
static bool SendPacket(SOCKET s,int32_t id,int32_t type,const std::string& body) {
    std::vector<char> p; PutInt(p,(int32_t)body.size()+10); PutInt(p,id); PutInt(p,type);
    p.insert(p.end(),body.begin(),body.end()); p.push_back(0); p.push_back(0);
    return SendAll(s,p.data(),(int)p.size());
}
static bool ReadPacket(SOCKET s,Packet& out) {
    char h[4]; if(!ReadAll(s,h,4))return false;
    uint32_t n=(uint8_t)h[0]|((uint32_t)(uint8_t)h[1]<<8)|((uint32_t)(uint8_t)h[2]<<16)|((uint32_t)(uint8_t)h[3]<<24);
    if(n<10||n>1024*1024)return false;
    std::vector<char> b(n); if(!ReadAll(s,b.data(),(int)n))return false;
    auto i32=[&](int o){uint32_t v=(uint8_t)b[o]|((uint32_t)(uint8_t)b[o+1]<<8)|((uint32_t)(uint8_t)b[o+2]<<16)|((uint32_t)(uint8_t)b[o+3]<<24);return (int32_t)v;};
    out.id=i32(0); out.type=i32(4); out.body.assign(b.data()+8,b.data()+n-2); return true;
}
static RconResult RunRcon(const std::wstring& hostW,const std::wstring& portW,const std::wstring& passW,const std::wstring& commandW) {
    RconResult rr;
    if(hostW.empty()||portW.empty()||passW.empty()) { rr.message=L"Заполни IP, порт и RCON-пароль."; return rr; }
    wchar_t* end=nullptr; long port=wcstol(portW.c_str(),&end,10);
    if(!end||*end||port<1||port>65535) { rr.message=L"Некорректный порт."; return rr; }
    WSADATA wd{}; if(WSAStartup(MAKEWORD(2,2),&wd)) { rr.message=L"Ошибка Winsock."; return rr; }
    addrinfo hints{}; hints.ai_family=AF_UNSPEC; hints.ai_socktype=SOCK_STREAM; hints.ai_protocol=IPPROTO_TCP;
    std::string host=WideToUtf8(hostW),portS=std::to_string(port); addrinfo* list=nullptr;
    if(getaddrinfo(host.c_str(),portS.c_str(),&hints,&list)!=0||!list) { WSACleanup(); rr.message=L"Не удалось разрешить адрес."; return rr; }
    SOCKET sock=INVALID_SOCKET;
    for(auto a=list;a;a=a->ai_next) {
        sock=socket(a->ai_family,a->ai_socktype,a->ai_protocol); if(sock==INVALID_SOCKET)continue;
        DWORD timeout=4000; setsockopt(sock,SOL_SOCKET,SO_RCVTIMEO,(char*)&timeout,sizeof(timeout)); setsockopt(sock,SOL_SOCKET,SO_SNDTIMEO,(char*)&timeout,sizeof(timeout));
        if(connect(sock,a->ai_addr,(int)a->ai_addrlen)==0)break;
        closesocket(sock); sock=INVALID_SOCKET;
    }
    freeaddrinfo(list);
    if(sock==INVALID_SOCKET) { int e=WSAGetLastError(); WSACleanup(); rr.message=L"TCP недоступен. Winsock: "+std::to_wstring(e)+L". Проверь RCON-порт и firewall."; return rr; }
    std::string pass=WideToUtf8(passW);
    if(!SendPacket(sock,1,3,pass)) { closesocket(sock); WSACleanup(); rr.message=L"Не удалось отправить авторизацию."; return rr; }
    SecureZeroMemory(pass.data(),pass.size());
    Packet auth;
    if(!ReadPacket(sock,auth)) { closesocket(sock); WSACleanup(); rr.message=L"Нет ответа авторизации RCON."; return rr; }
    if(auth.id==-1) { closesocket(sock); WSACleanup(); rr.message=L"Сервер отклонил RCON-пароль."; return rr; }
    if(auth.id!=1) { closesocket(sock); WSACleanup(); rr.message=L"Неожиданный пакет авторизации."; return rr; }
    std::string cmd=WideToUtf8(commandW.empty()?L"status":commandW);
    if(!SendPacket(sock,2,2,cmd)) { closesocket(sock); WSACleanup(); rr.message=L"Не удалось отправить команду."; return rr; }
    std::string response;
    Packet p;
    if(ReadPacket(sock,p)&&p.id==2) response=p.body;
    // Some Source servers split large replies. Collect immediately available continuation packets.
    u_long available=0;
    while(ioctlsocket(sock,FIONREAD,&available)==0&&available>=4) {
        Packet more; if(!ReadPacket(sock,more))break;
        if(more.id==2) response+=more.body;
        available=0;
    }
    closesocket(sock); WSACleanup();
    rr.success=true;
    size_t pl=response.find("players");
    if(pl!=std::string::npos) {
        size_t colon=response.find(':',pl);
        size_t open=response.find('(',colon==std::string::npos?pl:colon);
        size_t close=response.find(')',open==std::string::npos?pl:open);
        if(colon!=std::string::npos&&open!=std::string::npos&&close!=std::string::npos) {
            std::string current=response.substr(colon+1,open-colon-1);
            while(!current.empty()&&isspace((unsigned char)current.front()))current.erase(current.begin());
            while(!current.empty()&&isspace((unsigned char)current.back()))current.pop_back();
            std::string maximum=response.substr(open+1,close-open-1);
            size_t maxPos=maximum.find("max"); if(maxPos!=std::string::npos)maximum=maximum.substr(0,maxPos);
            while(!maximum.empty()&&isspace((unsigned char)maximum.back()))maximum.pop_back();
            rr.players=Utf8ToWide(current+" / "+maximum);
        }
    }
    rr.message=L"> "+commandW+L"\r\n"+(response.empty()?L"(команда выполнена; пустой ответ)":Utf8ToWide(response));
    return rr;
}

static bool IsLightTheme() {
    DWORD v=0,sz=sizeof(v); HKEY k=nullptr;
    if(RegOpenKeyExW(HKEY_CURRENT_USER,L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",0,KEY_READ,&k)==ERROR_SUCCESS) {
        RegQueryValueExW(k,L"SystemUsesLightTheme",nullptr,nullptr,(LPBYTE)&v,&sz); RegCloseKey(k);
    }
    return v!=0;
}
static void ApplyAcrylic(HWND h,bool hover=false) {
    if(!h)return;
    MARGINS m{-1,-1,-1,-1}; DwmExtendFrameIntoClientArea(h,&m);
    DWORD corner=DWMWCP_ROUND,dark=IsLightTheme()?0:1,none=DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(h,DWMWA_WINDOW_CORNER_PREFERENCE,&corner,sizeof(corner));
    DwmSetWindowAttribute(h,DWMWA_USE_IMMERSIVE_DARK_MODE,&dark,sizeof(dark));
    DwmSetWindowAttribute(h,DWMWA_BORDER_COLOR,&none,sizeof(none));
    if(!g_setWca) { HMODULE u=GetModuleHandleW(L"user32.dll"); if(u)g_setWca=(SetWindowCompositionAttribute_t)GetProcAddress(u,"SetWindowCompositionAttribute"); }
    if(g_setWca) {
        ACCENT_POLICY p{}; p.AccentState=ACCENT_ENABLE_ACRYLICBLURBEHIND;
        DWORD alpha=IsLightTheme()?(hover?0x92:0x6E):(hover?0x7A:0x58);
        DWORD tint=IsLightTheme()?0x00F7F5F3:0x00252220;
        p.GradientColor=(alpha<<24)|tint;
        WINDOWCOMPOSITIONATTRIBDATA d{19,&p,sizeof(p)};
        if(!g_setWca(h,&d)) { p.AccentState=ACCENT_ENABLE_BLURBEHIND; g_setWca(h,&d); }
    }
}
static bool EnsureFactories() {
    if(!g_d2d&&FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,&g_d2d)))return false;
    if(!g_write&&FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,__uuidof(IDWriteFactory),(IUnknown**)&g_write)))return false;
    return true;
}
static ID2D1HwndRenderTarget* Target(HWND h,ID2D1HwndRenderTarget*& rt) {
    if(!EnsureFactories())return nullptr; RECT r{}; GetClientRect(h,&r);
    UINT w=r.right-r.left,hh=r.bottom-r.top; if(!w||!hh)return nullptr;
    if(!rt) {
        auto props=D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED));
        auto hp=D2D1::HwndRenderTargetProperties(h,D2D1::SizeU(w,hh));
        if(FAILED(g_d2d->CreateHwndRenderTarget(props,hp,&rt)))return nullptr;
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    } else { auto s=rt->GetPixelSize(); if(s.width!=w||s.height!=hh)rt->Resize(D2D1::SizeU(w,hh)); }
    return rt;
}
static void Text(ID2D1RenderTarget* rt,const wchar_t* value,float x,float y,float w,float h,float size,D2D1_COLOR_F color,bool bold=false) {
    if(!g_write||!value)return; IDWriteTextFormat* f=nullptr;
    if(FAILED(g_write->CreateTextFormat(L"Segoe UI",nullptr,bold?DWRITE_FONT_WEIGHT_SEMI_BOLD:DWRITE_FONT_WEIGHT_NORMAL,DWRITE_FONT_STYLE_NORMAL,DWRITE_FONT_STRETCH_NORMAL,size,L"",&f)))return;
    ID2D1SolidColorBrush* b=nullptr;
    if(SUCCEEDED(rt->CreateSolidColorBrush(color,&b))) {
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        rt->DrawTextW(value,(UINT32)wcslen(value),f,D2D1::RectF(x,y,x+w,y+h),b,D2D1_DRAW_TEXT_OPTIONS_CLIP);
        b->Release();
    }
    f->Release();
}
static void Round(ID2D1RenderTarget* rt,float x,float y,float w,float h,float radius,D2D1_COLOR_F c,bool fill=true) {
    ID2D1SolidColorBrush* b=nullptr; if(FAILED(rt->CreateSolidColorBrush(c,&b)))return;
    auto rr=D2D1::RoundedRect(D2D1::RectF(x,y,x+w,y+h),radius,radius);
    if(fill)rt->FillRoundedRectangle(rr,b);else rt->DrawRoundedRectangle(rr,b,1.0f);
    b->Release();
}
static D2D1_COLOR_F FG() { return IsLightTheme()?D2D1::ColorF(0.10f,0.10f,0.12f,0.97f):D2D1::ColorF(0.95f,0.96f,0.98f,0.97f); }
static D2D1_COLOR_F MUTED() { return IsLightTheme()?D2D1::ColorF(0.38f,0.39f,0.42f,0.9f):D2D1::ColorF(0.68f,0.70f,0.74f,0.9f); }
static D2D1_COLOR_F SURFACE() { return IsLightTheme()?D2D1::ColorF(1,1,1,0.38f):D2D1::ColorF(1,1,1,0.065f); }
static void RenderPill(HWND h) {
    auto rt=Target(h,g_pillRt); if(!rt)return; auto s=rt->GetSize(); rt->BeginDraw(); rt->Clear(D2D1::ColorF(0,0,0,0));
    Round(rt,0.5f,0.5f,s.width-1,s.height-1,8,IsLightTheme()?D2D1::ColorF(0,0,0,0.10f):D2D1::ColorF(1,1,1,0.13f),false);
    Round(rt,9,9,7,7,4,g_busy?D2D1::ColorF(1,0.72f,0.25f,1):g_expanded?D2D1::ColorF(0.86f,0.13f,0.11f,1):(g_lightTaskbar?D2D1::ColorF(0.2f,0.65f,0.35f,1):D2D1::ColorF(0.86f,0.13f,0.11f,1)));
    Text(rt,L"SERVER PANEL",24,2,s.width-30,18,11,FG(),true);
    Text(rt,g_busy?L"ВЫПОЛНЕНИЕ":(g_online?g_players.c_str():L"НЕТ СВЯЗИ"),24,16,s.width-30,13,8,MUTED());
    rt->EndDraw();
}
static void RenderPopup(HWND h) {
    auto rt=Target(h,g_popupRt); if(!rt)return; auto s=rt->GetSize();
    rt->BeginDraw(); rt->Clear(D2D1::ColorF(0,0,0,0));
    float a=std::max(0.2f,std::min(1.0f,(float)g_animStep/10.0f));
    Round(rt,0.5f,0.5f,s.width-1,s.height-1,12,IsLightTheme()?D2D1::ColorF(0,0,0,0.13f*a):D2D1::ColorF(1,1,1,0.14f*a),false);
    Round(rt,14,14,4,22,2,D2D1::ColorF(0.86f,0.13f,0.11f,a));
    Text(rt,L"FENIX ROLEPLAY",27,11,220,16,9,MUTED(),true);
    Text(rt,L"ServerPanel",27,28,260,25,17,FG(),true);
    Text(rt,g_busy?L"● ВЫПОЛНЕНИЕ":(g_online?L"● ПОДКЛЮЧЕНО":L"● НЕ ПОДКЛЮЧЕНО"),s.width-145,20,130,18,8,
         g_busy?D2D1::ColorF(1,0.72f,0.25f,1):(g_online?D2D1::ColorF(0.3f,0.82f,0.48f,1):D2D1::ColorF(0.86f,0.30f,0.26f,1)),true);
    // Server summary card
    Round(rt,14,62,s.width-28,62,10,D2D1::ColorF(1,1,1,0.055f));
    Round(rt,26,75,5,34,2,D2D1::ColorF(0.86f,0.13f,0.11f,1));
    Text(rt,L"ИГРОВОЙ СЕРВЕР",42,70,180,13,8,MUTED(),true);
    Text(rt,L"212.22.85.14 : 27000",42,87,220,19,12,FG(),true);
    Round(rt,s.width-151,83,1,23,0.5f,D2D1::ColorF(1,1,1,0.13f));
    Text(rt,g_online?g_players.c_str():L"ОЖИДАНИЕ",s.width-139,87,116,17,9,g_online?D2D1::ColorF(0.35f,0.86f,0.52f,1):MUTED(),true);

    Text(rt,L"SERVER SETTINGS",16,139,220,15,9,FG(),true);
    Text(rt,L"IP / PORT / RCON",16,153,350,13,8,MUTED());
    Text(rt,L"IP:",26,174,150,12,8,MUTED(),true);
    Text(rt,L"PORT:",286,174,100,12,8,MUTED(),true);
    Text(rt,L"RCON:",26,226,180,12,8,MUTED(),true);
    Text(rt,L"SERVER CONSOLE",16,320,220,15,9,FG(),true);
    Round(rt,14,339,s.width-28,62,9,D2D1::ColorF(0,0,0,0.16f));
    Round(rt,14,339,s.width-28,62,9,D2D1::ColorF(1,1,1,0.09f),false);
    Text(rt,L"Ответ сервера появится после выполнения команды",26,350,s.width-52,16,9,MUTED());
    Text(rt,L"RCON-КОНСОЛЬ",16,414,180,14,9,FG(),true);
    Text(rt,L"Вводи команды Source RCON",16,469,300,14,8,MUTED());
    rt->EndDraw();
}
static bool GetRectForClass(const wchar_t* cls,RECT& r) {
    HWND h=FindWindowW(cls,nullptr); return h&&IsWindowVisible(h)&&GetWindowRect(h,&r);
}

static void PlacePanel(bool expanded);
static bool IsForegroundMaximized() {
    HWND foreground = GetForegroundWindow();
    if (!foreground || foreground == g_pill || foreground == g_popup || foreground == g_controller) return false;
    if (GetWindowThreadProcessId(foreground, nullptr) == GetCurrentProcessId()) return false;
    if (!IsWindowVisible(foreground) || IsIconic(foreground)) return false;
    WINDOWPLACEMENT wp{}; wp.length = sizeof(wp);
    if (!GetWindowPlacement(foreground, &wp)) return false;
    return wp.showCmd == SW_SHOWMAXIMIZED;
}
static void UpdateAutoHide() {
    if (!g_pill || !IsWindow(g_pill)) return;
    bool hide = g_autoHide && IsForegroundMaximized();
    if (hide == g_pillHidden) return;
    g_pillHidden = hide;
    if (hide) { ShowWindow(g_pill, SW_HIDE); if (g_popup) ShowWindow(g_popup, SW_HIDE); }
    else PlacePanel(g_expanded);
}
static void SavePanelSettings() {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\FenixRoleplay\\ServerPanel", 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
    wchar_t host[256]{}, portText[32]{}; GetWindowTextW(g_host, host, 256); GetWindowTextW(g_port, portText, 32);
    DWORD autoHide = g_autoHide ? 1 : 0; wchar_t* end = nullptr; unsigned long port = wcstoul(portText, &end, 10);
    RegSetValueExW(key, L"AutoHide", 0, REG_DWORD, (const BYTE*)&autoHide, sizeof(autoHide));
    RegSetValueExW(key, L"Host", 0, REG_SZ, (const BYTE*)host, (DWORD)((wcslen(host)+1)*sizeof(wchar_t)));
    if (end && *end == 0 && port >= 1 && port <= 65535) RegSetValueExW(key, L"Port", 0, REG_DWORD, (const BYTE*)&port, sizeof(port));
    RegCloseKey(key);
}
static void LoadPanelSettings() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\FenixRoleplay\\ServerPanel", 0, KEY_READ, &key) != ERROR_SUCCESS) return;
    DWORD value = 1, size = sizeof(value);
    if (RegQueryValueExW(key, L"AutoHide", nullptr, nullptr, (BYTE*)&value, &size) == ERROR_SUCCESS) g_autoHide = value != 0;
    wchar_t host[256]{}; size = sizeof(host);
    if (RegQueryValueExW(key, L"Host", nullptr, nullptr, (BYTE*)host, &size) == ERROR_SUCCESS && host[0]) SetWindowTextW(g_host, host);
    DWORD port = 27000; size = sizeof(port);
    if (RegQueryValueExW(key, L"Port", nullptr, nullptr, (BYTE*)&port, &size) == ERROR_SUCCESS) SetWindowTextW(g_port, std::to_wstring(port).c_str());
    RegCloseKey(key);
    if (g_autohide) SendMessageW(g_autohide, BM_SETCHECK, g_autoHide ? BST_CHECKED : BST_UNCHECKED, 0);
}

static void PlacePanel(bool expanded) {
    if(!g_pill)return;
    RECT work{}; SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
    RECT quota{},media{},taskbar{}; int pillW=156,pillH=32;
    HWND taskbarHwnd=FindWindowW(L"Shell_TrayWnd",nullptr);
    bool hasTaskbar=taskbarHwnd&&GetWindowRect(taskbarHwnd,&taskbar);
    int x=hasTaskbar?taskbar.right-pillW-24:work.right-pillW-18;
    int y=hasTaskbar?taskbar.top+(taskbar.bottom-taskbar.top-pillH)/2:work.bottom-pillH-8;
    if(GetRectForClass(kQuotaClass,quota)) { x=quota.left-pillW-7; y=quota.top+(quota.bottom-quota.top-pillH)/2; }
    else if(GetRectForClass(kMediaClass,media)) { x=media.left-pillW-7; y=media.top+(media.bottom-media.top-pillH)/2; }
    const int workLeft=static_cast<int>(work.left);
    const int workTop=static_cast<int>(work.top);
    const int workRight=static_cast<int>(work.right);
    const int workBottom=static_cast<int>(work.bottom);
    const int minX=workLeft+4;
    const int maxX=workRight-pillW-4;
    const int minY=workTop+4;
    const int maxY=workBottom-pillH-4;
    x=std::max<int>(minX,std::min<int>(x,maxX));
    if(!hasTaskbar) y=std::max<int>(minY,std::min<int>(y,maxY));
    SetWindowPos(g_pill,HWND_TOPMOST,x,y,pillW,pillH,SWP_NOACTIVATE|SWP_SHOWWINDOW);
    if(expanded) {
        int px=x-274; int py=y-g_popupH-8;
        if(px<workLeft+4)px=std::min<int>(workRight-g_popupW-4,x);
        if(py<workTop+4)py=y+pillH+8;
        if(px+g_popupW>workRight-4)px=workRight-g_popupW-4;
        if(py+g_popupH>workBottom-4)py=workBottom-g_popupH-4;
        g_popupX=px; g_popupTargetY=py; g_popupY=py+12;
        SetWindowPos(g_popup,HWND_TOPMOST,px,g_popupY,g_popupW,g_popupH,SWP_NOACTIVATE|SWP_SHOWWINDOW);
        ApplyAcrylic(g_popup); g_animStep=0; SetTimer(g_popup,TIMER_ANIMATION,15,nullptr);
        ShowWindow(g_host,SW_SHOW); ShowWindow(g_port,SW_SHOW); ShowWindow(g_password,SW_SHOW);
        ShowWindow(g_command,SW_SHOW); ShowWindow(g_output,SW_SHOW); ShowWindow(g_test,SW_SHOW); ShowWindow(g_execute,SW_SHOW); ShowWindow(g_save,SW_SHOW); ShowWindow(g_load,SW_SHOW); ShowWindow(g_disconnect,SW_SHOW); ShowWindow(g_autohide,SW_SHOW);
        SetWindowPos(g_host,nullptr,26,190,250,29,SWP_NOZORDER);
        SetWindowPos(g_port,nullptr,286,190,118,29,SWP_NOZORDER);
        SetWindowPos(g_password,nullptr,26,242,378,29,SWP_NOZORDER);
        SetWindowPos(g_save,nullptr,26,280,88,30,SWP_NOZORDER);
        SetWindowPos(g_load,nullptr,120,280,88,30,SWP_NOZORDER);
        SetWindowPos(g_disconnect,nullptr,214,280,190,30,SWP_NOZORDER);
        SetWindowPos(g_test,nullptr,26,313,378,30,SWP_NOZORDER);
        SetWindowPos(g_output,nullptr,26,339,378,62,SWP_NOZORDER);
        SetWindowPos(g_autohide,nullptr,250,25,154,22,SWP_NOZORDER);
        SetWindowPos(g_command,nullptr,26,432,286,29,SWP_NOZORDER);
        SetWindowPos(g_execute,nullptr,318,432,86,29,SWP_NOZORDER);
        InvalidateRect(g_popup,nullptr,FALSE);
    } else {
        ShowWindow(g_host,SW_HIDE); ShowWindow(g_port,SW_HIDE); ShowWindow(g_password,SW_HIDE); ShowWindow(g_command,SW_HIDE); ShowWindow(g_output,SW_HIDE); ShowWindow(g_test,SW_HIDE); ShowWindow(g_execute,SW_HIDE); ShowWindow(g_save,SW_HIDE); ShowWindow(g_load,SW_HIDE); ShowWindow(g_disconnect,SW_HIDE); ShowWindow(g_autohide,SW_HIDE);
        if(g_popup)ShowWindow(g_popup,SW_HIDE);
    }
    InvalidateRect(g_pill,nullptr,FALSE);
}
static void SubmitCommand(HWND hwnd) {
    if(g_busy)return;
    wchar_t host[256]{},port[32]{},pass[512]{},cmd[1024]{};
    GetWindowTextW(g_host,host,256); GetWindowTextW(g_port,port,32);
    GetWindowTextW(g_password,pass,512); GetWindowTextW(g_command,cmd,1024);
    if(!cmd[0])wcscpy_s(cmd,1024,L"status");
    g_busy=true; EnableWindow(g_test,FALSE); EnableWindow(g_execute,FALSE); InvalidateRect(g_pill,nullptr,FALSE); InvalidateRect(g_popup,nullptr,FALSE);
    std::wstring h=host,p=port,pw=pass,c=cmd; SecureZeroMemory(pass,sizeof(pass));
    SetWindowTextW(g_command,L"");
    SetWindowTextW(g_output,L"Выполняется запрос к серверу...");
    std::thread([hwnd,h,p,pw,c]() mutable {
        RconResult r=RunRcon(h,p,pw,c);
        if(!pw.empty())SecureZeroMemory(pw.data(),pw.size()*sizeof(wchar_t));
        auto* result=new RconResult(std::move(r));
        if(!PostMessageW(hwnd,WM_RCON_RESULT,0,(LPARAM)result))delete result;
    }).detach();
    if(!pw.empty())SecureZeroMemory(pw.data(),pw.size()*sizeof(wchar_t));
}
static LRESULT CALLBACK PillProc(HWND h,UINT m,WPARAM w,LPARAM l) {
    switch(m) {
    case WM_PAINT:{PAINTSTRUCT ps;BeginPaint(h,&ps);RenderPill(h);EndPaint(h,&ps);return 0;}
    case WM_ERASEBKGND:return 1;
    case WM_MOUSEMOVE:ApplyAcrylic(h,true);return 0;
    case WM_LBUTTONUP: if(g_expanded){g_expanded=false;PlacePanel(false);}else{g_expanded=true;PlacePanel(true);} return 0;
    case WM_TIMER: if(w==TIMER_POSITION){if(!g_expanded && !g_pillHidden)PlacePanel(false);return 0;} if(w==TIMER_AUTOHIDE){UpdateAutoHide();return 0;} break;
    case WM_CLOSE: PostQuitMessage(0); return 0;
    case WM_DESTROY: KillTimer(h,TIMER_POSITION); KillTimer(h,TIMER_AUTOHIDE); if(g_pillRt){g_pillRt->Release();g_pillRt=nullptr;} return 0;
    }
    return DefWindowProcW(h,m,w,l);
}
static LRESULT CALLBACK PopupProc(HWND h,UINT m,WPARAM w,LPARAM l) {
    switch(m) {
    case WM_PAINT:{PAINTSTRUCT ps;BeginPaint(h,&ps);RenderPopup(h);EndPaint(h,&ps);return 0;}
    case WM_ERASEBKGND:return 1;
    case WM_TIMER:
        if(w==TIMER_ANIMATION) {
            if(g_animStep<10)++g_animStep;
            float t=(float)g_animStep/10.0f; float ease=1.0f-(1.0f-t)*(1.0f-t)*(1.0f-t);
            int y=g_popupY+(int)((g_popupTargetY-g_popupY)*ease);
            SetWindowPos(h,HWND_TOPMOST,g_popupX,y,g_popupW,g_popupH,SWP_NOACTIVATE|SWP_SHOWWINDOW);
            InvalidateRect(h,nullptr,FALSE); if(g_animStep>=10)KillTimer(h,TIMER_ANIMATION); return 0;
        } break;
    case WM_COMMAND:
        if(LOWORD(w)==ID_TEST || LOWORD(w)==ID_EXECUTE) { SubmitCommand(g_controller); return 0; }
        if (LOWORD(w)==ID_SAVE) { SavePanelSettings(); SetWindowTextW(g_output,L"Settings saved. RCON password is not stored."); return 0; }
        if (LOWORD(w)==ID_LOAD) { LoadPanelSettings(); SetWindowTextW(g_output,L"Settings loaded."); return 0; }
        if (LOWORD(w)==ID_DISCONNECT) { SetWindowTextW(g_password,L""); g_online=false; g_players=L"-- / --"; SetWindowTextW(g_output,L"Password cleared; connection status reset."); InvalidateRect(g_pill,nullptr,FALSE); return 0; }
        if (LOWORD(w)==ID_AUTOHIDE) { g_autoHide=SendMessageW(g_autohide,BM_GETCHECK,0,0)==BST_CHECKED; SavePanelSettings(); UpdateAutoHide(); return 0; }
        break;
    case WM_CTLCOLOREDIT: {
        HDC dc=(HDC)w; SetTextColor(dc,RGB(246,246,248)); SetBkColor(dc,RGB(31,31,34));
        return (LRESULT)g_editBrush;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc=(HDC)w; SetTextColor(dc,RGB(224,224,228)); SetBkColor(dc,RGB(31,31,34));
        return (LRESULT)g_editBrush;
    }
    case WM_DRAWITEM: {
        auto* dis=(DRAWITEMSTRUCT*)l;
        if(dis && (dis->CtlID==ID_TEST || dis->CtlID==ID_EXECUTE || dis->CtlID==ID_SAVE || dis->CtlID==ID_LOAD || dis->CtlID==ID_DISCONNECT)) {
            bool pressed=(dis->itemState&ODS_SELECTED)!=0;
            bool disabled=(dis->itemState&ODS_DISABLED)!=0;
            COLORREF bg=disabled?RGB(55,55,57):(pressed?RGB(125,27,25):RGB(218,33,27));
            HBRUSH br=CreateSolidBrush(bg); FillRect(dis->hDC,&dis->rcItem,br); DeleteObject(br);
            HPEN pen=CreatePen(PS_SOLID,1,RGB(235,78,70)); HGDIOBJ oldPen=SelectObject(dis->hDC,pen);
            HGDIOBJ oldBrush=SelectObject(dis->hDC,GetStockObject(NULL_BRUSH));
            RoundRect(dis->hDC,dis->rcItem.left,dis->rcItem.top,dis->rcItem.right,dis->rcItem.bottom,10,10);
            SelectObject(dis->hDC,oldBrush); SelectObject(dis->hDC,oldPen); DeleteObject(pen);
            wchar_t label[128]{}; GetWindowTextW(dis->hwndItem,label,128);
            SetBkMode(dis->hDC,TRANSPARENT); SetTextColor(dis->hDC,RGB(255,255,255));
            HFONT oldFont=(HFONT)SelectObject(dis->hDC,g_controlFont);
            DrawTextW(dis->hDC,label,-1,&dis->rcItem,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
            SelectObject(dis->hDC,oldFont); return TRUE;
        }
        break;
    }
    case WM_CREATE: {
        g_host=CreateWindowExW(0,L"EDIT",L"212.22.85.14",WS_CHILD|ES_AUTOHSCROLL,0,0,0,0,h,(HMENU)ID_HOST,nullptr,nullptr);
        g_port=CreateWindowExW(0,L"EDIT",L"27000",WS_CHILD|ES_AUTOHSCROLL,0,0,0,0,h,(HMENU)ID_PORT,nullptr,nullptr);
        g_password=CreateWindowExW(0,L"EDIT",L"",WS_CHILD|ES_PASSWORD|ES_AUTOHSCROLL,0,0,0,0,h,(HMENU)ID_PASSWORD,nullptr,nullptr);
        g_test=CreateWindowW(L"BUTTON",L"Проверить подключение",WS_CHILD|BS_OWNERDRAW,0,0,0,0,h,(HMENU)ID_TEST,nullptr,nullptr);
        g_output=CreateWindowExW(0,L"EDIT",L"Ожидание ответа сервера.",WS_CHILD|ES_MULTILINE|ES_READONLY|ES_AUTOVSCROLL|WS_VSCROLL,0,0,0,0,h,(HMENU)ID_OUTPUT,nullptr,nullptr);
        g_command=CreateWindowExW(0,L"EDIT",L"status",WS_CHILD|ES_AUTOHSCROLL,0,0,0,0,h,(HMENU)ID_COMMAND,nullptr,nullptr);
        g_execute=CreateWindowW(L"BUTTON",L"Run",WS_CHILD|BS_OWNERDRAW,0,0,0,0,h,(HMENU)ID_EXECUTE,nullptr,nullptr);
        g_save=CreateWindowW(L"BUTTON",L"Save",WS_CHILD|BS_OWNERDRAW,0,0,0,0,h,(HMENU)ID_SAVE,nullptr,nullptr);
        g_load=CreateWindowW(L"BUTTON",L"Load",WS_CHILD|BS_OWNERDRAW,0,0,0,0,h,(HMENU)ID_LOAD,nullptr,nullptr);
        g_disconnect=CreateWindowW(L"BUTTON",L"Disconnect",WS_CHILD|BS_OWNERDRAW,0,0,0,0,h,(HMENU)ID_DISCONNECT,nullptr,nullptr);
        g_autohide=CreateWindowW(L"BUTTON",L"Auto-hide",WS_CHILD|BS_AUTOCHECKBOX,0,0,0,0,h,(HMENU)ID_AUTOHIDE,nullptr,nullptr);
        g_editBrush=CreateSolidBrush(RGB(31,31,34));
        g_controlFont=CreateFontW(-16,0,0,0,FW_MEDIUM,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH|FF_DONTCARE,L"Segoe UI");
        HWND controls[]={g_host,g_port,g_password,g_command,g_output,g_test,g_execute,g_save,g_load,g_disconnect,g_autohide};
        for(HWND control:controls) if(control) SendMessageW(control,WM_SETFONT,(WPARAM)g_controlFont,TRUE);
        SendMessageW(g_host,EM_SETLIMITTEXT,255,0); SendMessageW(g_password,EM_SETLIMITTEXT,511,0); SendMessageW(g_command,EM_SETLIMITTEXT,1023,0);
        LoadPanelSettings();
        for(HWND edit:{g_host,g_port,g_password,g_command}) SendMessageW(edit,EM_SETMARGINS,EC_LEFTMARGIN|EC_RIGHTMARGIN,MAKELONG(8,8));
        SendMessageW(g_output,EM_SETMARGINS,EC_LEFTMARGIN|EC_RIGHTMARGIN,MAKELONG(8,8));
        return 0;
    }
    case WM_DESTROY: if(g_popupRt){g_popupRt->Release();g_popupRt=nullptr;} return 0;
    }
    return DefWindowProcW(h,m,w,l);
}
static LRESULT CALLBACK MainProc(HWND h,UINT m,WPARAM w,LPARAM l) {
    switch(m) {
    case WM_CREATE: PlacePanel(false); if(g_pill)SetTimer(g_pill,TIMER_POSITION,1500,nullptr); return 0;
    case WM_COMMAND:
        if(LOWORD(w)==ID_TEST || LOWORD(w)==ID_EXECUTE) { SubmitCommand(g_controller); return 0; }
        break;
    case WM_RCON_RESULT: {
        auto* r=(RconResult*)l; if(r){g_busy=false; g_online=r->success; EnableWindow(g_test,TRUE); EnableWindow(g_execute,TRUE); if(!r->players.empty())g_players=r->players; SetWindowTextW(g_output,r->message.c_str());
            SetWindowTextW(g_command,L"");
            InvalidateRect(g_popup,nullptr,FALSE); InvalidateRect(g_pill,nullptr,FALSE); delete r;
        } return 0;
    }
    case WM_CLOSE:g_expanded=false;PlacePanel(false);return 0;
    case WM_DESTROY:PostQuitMessage(0);return 0;
    }
    return DefWindowProcW(h,m,w,l);
}
static DWORD WINAPI UiThread(void*) {
    WNDCLASSEXW a{};a.cbSize=sizeof(a);a.lpfnWndProc=PillProc;a.hInstance=GetModuleHandleW(nullptr);a.hCursor=LoadCursorW(nullptr,IDC_ARROW);a.lpszClassName=kPillClass;RegisterClassExW(&a);
    WNDCLASSEXW b{};b.cbSize=sizeof(b);b.lpfnWndProc=PopupProc;b.hInstance=a.hInstance;b.hCursor=a.hCursor;b.lpszClassName=kPopupClass;RegisterClassExW(&b);
    WNDCLASSEXW c{};c.cbSize=sizeof(c);c.lpfnWndProc=MainProc;c.hInstance=a.hInstance;c.lpszClassName=L"WH_FenixRconController";RegisterClassExW(&c);
    g_pill=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_TOPMOST|WS_EX_NOACTIVATE,kPillClass,L"",WS_POPUP,0,0,156,32,nullptr,nullptr,a.hInstance,nullptr);
    g_popup=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_TOPMOST,kPopupClass,L"",WS_POPUP,0,0,g_popupW,g_popupH,nullptr,nullptr,a.hInstance,nullptr);
     g_controller=CreateWindowExW(0,L"WH_FenixRconController",L"",WS_POPUP,0,0,1,1,nullptr,nullptr,a.hInstance,nullptr);
    if(g_pill&&g_popup&&g_controller) {
        PlacePanel(false); SetTimer(g_pill,TIMER_POSITION,1500,nullptr); SetTimer(g_pill,TIMER_AUTOHIDE,500,nullptr);
        ShowWindow(g_pill,SW_SHOWNOACTIVATE); ApplyAcrylic(g_pill); UpdateWindow(g_pill);
        MSG msg{}; while(!g_stopping.load()&&GetMessageW(&msg,nullptr,0,0)>0){TranslateMessage(&msg);DispatchMessageW(&msg);}
        if(IsWindow(g_controller))DestroyWindow(g_controller);
    }
    if(g_pill&&IsWindow(g_pill))DestroyWindow(g_pill);
    if(g_popup&&IsWindow(g_popup))DestroyWindow(g_popup);
    UnregisterClassW(kPillClass,a.hInstance);UnregisterClassW(kPopupClass,a.hInstance);UnregisterClassW(L"WH_FenixRconController",a.hInstance);
    if(g_d2d){g_d2d->Release();g_d2d=nullptr;} if(g_write){g_write->Release();g_write=nullptr;}
    if(g_editBrush){DeleteObject(g_editBrush);g_editBrush=nullptr;}
    if(g_controlFont){DeleteObject(g_controlFont);g_controlFont=nullptr;}
    return 0;
}
BOOL Wh_ModInit() {
    g_stopping=false; g_lightTaskbar=IsLightTheme();
    g_uiThread=CreateThread(nullptr,0,UiThread,nullptr,0,nullptr); return g_uiThread!=nullptr;
}
void Wh_ModUninit() {
    g_stopping=true; if(g_pill&&IsWindow(g_pill))PostMessageW(g_pill,WM_CLOSE,0,0);
    if(g_uiThread){WaitForSingleObject(g_uiThread,3000);CloseHandle(g_uiThread);g_uiThread=nullptr;}
}
