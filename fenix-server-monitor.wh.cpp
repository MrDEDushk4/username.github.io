// ==WindhawkMod==
// @id              fenix-server-monitor
// @name            Fenix Server Monitor
// @description     Compact taskbar panel for testing and using a Garry's Mod Source RCON connection.
// @version         0.1.0
// @author          Fenix Roleplay
// @include         explorer.exe
// @compilerOptions -luser32 -lgdi32 -lws2_32 -ldwmapi
// ==/WindhawkMod==

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dwmapi.h>

#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <cstdint>
#include <sstream>

static const wchar_t* kClassName = L"FenixServerMonitorWindow";
static const wchar_t* kMediaPillClass = L"WH_AntigravityMediaPill";
static const wchar_t* kQuotaPillClass = L"WH_AntigravityQuotaPill";
static constexpr UINT WM_RCON_RESULT = WM_APP + 71;
static constexpr int ID_TOGGLE = 1001;
static constexpr int ID_HOST = 1002;
static constexpr int ID_PORT = 1003;
static constexpr int ID_PASSWORD = 1004;
static constexpr int ID_TEST = 1005;
static constexpr int ID_STATUS = 1006;
static constexpr int ID_OUTPUT = 1007;

static HWND g_window = nullptr;
static HWND g_toggle = nullptr;
static HWND g_host = nullptr;
static HWND g_port = nullptr;
static HWND g_password = nullptr;
static HWND g_test = nullptr;
static HWND g_status = nullptr;
static HWND g_output = nullptr;
static HANDLE g_uiThread = nullptr;
static DWORD g_uiThreadId = 0;
static std::atomic<bool> g_stopping{false};
static bool g_expanded = false;
static bool g_busy = false;

struct RconResult {
    bool success = false;
    std::wstring message;
};

static std::wstring Utf8ToWide(const std::string& value) {
    if (value.empty()) return L"";
    int count = MultiByteToWideChar(CP_UTF8, 0, value.c_str(),
                                    static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0) return L"";
    std::wstring result(count, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(),
                        static_cast<int>(value.size()), result.data(), count);
    return result;
}

static bool SendAll(SOCKET s, const char* data, int length) {
    int sent = 0;
    while (sent < length) {
        int n = send(s, data + sent, length - sent, 0);
        if (n <= 0) return false;
        sent += n;
    }
    return true;
}

static bool ReceiveAll(SOCKET s, char* data, int length) {
    int received = 0;
    while (received < length) {
        int n = recv(s, data + received, length - received, 0);
        if (n <= 0) return false;
        received += n;
    }
    return true;
}

static void AppendInt32(std::vector<char>& packet, int32_t value) {
    for (int i = 0; i < 4; ++i)
        packet.push_back(static_cast<char>((static_cast<uint32_t>(value) >> (i * 8)) & 0xFF));
}

static bool SendPacket(SOCKET s, int32_t id, int32_t type, const std::string& body) {
    std::vector<char> packet;
    int32_t size = static_cast<int32_t>(body.size()) + 10;
    AppendInt32(packet, size);
    AppendInt32(packet, id);
    AppendInt32(packet, type);
    packet.insert(packet.end(), body.begin(), body.end());
    packet.push_back('\0');
    packet.push_back('\0');
    return SendAll(s, packet.data(), static_cast<int>(packet.size()));
}

struct Packet {
    int32_t id = 0;
    int32_t type = 0;
    std::string body;
};

static bool ReceivePacket(SOCKET s, Packet& packet) {
    char sizeBytes[4]{};
    if (!ReceiveAll(s, sizeBytes, 4)) return false;

    uint32_t size =
        static_cast<uint8_t>(sizeBytes[0]) |
        (static_cast<uint32_t>(static_cast<uint8_t>(sizeBytes[1])) << 8) |
        (static_cast<uint32_t>(static_cast<uint8_t>(sizeBytes[2])) << 16) |
        (static_cast<uint32_t>(static_cast<uint8_t>(sizeBytes[3])) << 24);

    if (size < 10 || size > 1024 * 1024) return false;
    std::vector<char> data(size);
    if (!ReceiveAll(s, data.data(), static_cast<int>(size))) return false;

    auto readInt = [&](int offset) -> int32_t {
        uint32_t v =
            static_cast<uint8_t>(data[offset]) |
            (static_cast<uint32_t>(static_cast<uint8_t>(data[offset + 1])) << 8) |
            (static_cast<uint32_t>(static_cast<uint8_t>(data[offset + 2])) << 16) |
            (static_cast<uint32_t>(static_cast<uint8_t>(data[offset + 3])) << 24);
        return static_cast<int32_t>(v);
    };

    packet.id = readInt(0);
    packet.type = readInt(4);
    packet.body.assign(data.data() + 8, data.data() + size - 2);
    return true;
}

static RconResult TestRcon(const std::wstring& host, const std::wstring& portText,
                           const std::wstring& password) {
    RconResult result;
    if (host.empty() || portText.empty() || password.empty()) {
        result.message = L"Укажи IP, порт и RCON-пароль.";
        return result;
    }

    wchar_t* end = nullptr;
    long portValue = wcstol(portText.c_str(), &end, 10);
    if (!end || *end != L'\0' || portValue < 1 || portValue > 65535) {
        result.message = L"Некорректный порт. Допустимый диапазон: 1–65535.";
        return result;
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        result.message = L"Не удалось инициализировать Winsock.";
        return result;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    std::string hostUtf8(host.begin(), host.end());
    std::string portUtf8(portText.begin(), portText.end());
    addrinfo* addresses = nullptr;
    int gai = getaddrinfo(hostUtf8.c_str(), portUtf8.c_str(), &hints, &addresses);
    if (gai != 0 || !addresses) {
        WSACleanup();
        result.message = L"Не удалось разрешить адрес сервера.";
        return result;
    }

    SOCKET sock = INVALID_SOCKET;
    for (addrinfo* ai = addresses; ai; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET) continue;

        DWORD timeoutMs = 3500;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

        if (connect(sock, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0) break;
        closesocket(sock);
        sock = INVALID_SOCKET;
    }
    freeaddrinfo(addresses);

    if (sock == INVALID_SOCKET) {
        int error = WSAGetLastError();
        WSACleanup();
        result.message = L"TCP-подключение не удалось. Проверь IP, порт и доступность RCON. Код Winsock: " +
                         std::to_wstring(error);
        return result;
    }

    std::string passwordUtf8(password.begin(), password.end());
    if (!SendPacket(sock, 1, 3, passwordUtf8)) {
        closesocket(sock);
        WSACleanup();
        result.message = L"Не удалось отправить запрос авторизации RCON.";
        return result;
    }

    Packet auth;
    if (!ReceivePacket(sock, auth)) {
        closesocket(sock);
        WSACleanup();
        result.message = L"Сервер не ответил на авторизацию. Возможно, это не RCON-порт.";
        return result;
    }

    if (auth.id == -1) {
        closesocket(sock);
        WSACleanup();
        result.message = L"Сервер отклонил пароль RCON.";
        return result;
    }
    if (auth.id != 1) {
        closesocket(sock);
        WSACleanup();
        result.message = L"Получен неожиданный ответ RCON.";
        return result;
    }

    if (!SendPacket(sock, 2, 2, "status")) {
        closesocket(sock);
        WSACleanup();
        result.message = L"Авторизация успешна, но команду status отправить не удалось.";
        return result;
    }

    Packet response;
    if (!ReceivePacket(sock, response)) {
        closesocket(sock);
        WSACleanup();
        result.success = true;
        result.message = L"RCON авторизация успешна. Ответ на status не получен.";
        return result;
    }

    closesocket(sock);
    WSACleanup();

    result.success = true;
    std::wstring output = Utf8ToWide(response.body);
    result.message = L"RCON подключён успешно.\r\n\r\nОтвет команды status:\r\n" +
                     (output.empty() ? L"(пустой ответ)" : output);
    return result;
}

static bool GetWindowRectByClass(const wchar_t* className, RECT& rect) {
    HWND h = FindWindowW(className, nullptr);
    if (!h || !IsWindowVisible(h)) return false;
    return GetWindowRect(h, &rect) != FALSE;
}

static void SetExpanded(bool expanded) {
    g_expanded = expanded;
    if (!g_window) return;

    // Position relative to the actual taskbar and existing Antigravity panels.
    // Prefer a free slot immediately to the left of Quota, then Media.
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int width = expanded ? 440 : 230;
    int height = expanded ? 350 : 38;
    int x = work.right - width - 18;
    int y = work.bottom - height - 12;

    RECT quotaRect{}, mediaRect{};
    if (GetWindowRectByClass(kQuotaPillClass, quotaRect)) {
        x = quotaRect.left - width - 8;
        y = quotaRect.bottom - height;
    } else if (GetWindowRectByClass(kMediaPillClass, mediaRect)) {
        x = mediaRect.left - width - 8;
        y = mediaRect.bottom - height;
    }

    // Keep the panel inside the current work area on any monitor/resolution.
    if (x < work.left + 4) x = work.left + 4;
    if (x + width > work.right - 4) x = work.right - width - 4;
    if (y < work.top + 4) y = work.top + 4;
    if (y + height > work.bottom - 4) y = work.bottom - height - 4;

    SetWindowPos(g_window, HWND_TOPMOST, x, y, width, height,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);

    ShowWindow(g_host, expanded ? SW_SHOW : SW_HIDE);
    ShowWindow(g_port, expanded ? SW_SHOW : SW_HIDE);
    ShowWindow(g_password, expanded ? SW_SHOW : SW_HIDE);
    ShowWindow(g_test, expanded ? SW_SHOW : SW_HIDE);
    ShowWindow(g_status, expanded ? SW_SHOW : SW_HIDE);
    ShowWindow(g_output, expanded ? SW_SHOW : SW_HIDE);
    SetWindowTextW(g_toggle, expanded ? L"FENIX SERVER  |  Свернуть" : L"FENIX SERVER  |  -- игроков  |  OFFLINE");
}

static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_toggle = CreateWindowW(L"BUTTON", L"FENIX SERVER  |  -- игроков  |  OFFLINE",
            WS_CHILD | WS_VISIBLE | BS_FLAT, 6, 5, 418, 28, hwnd,
            reinterpret_cast<HMENU>(ID_TOGGLE), nullptr, nullptr);

        CreateWindowW(L"STATIC", L"Адрес сервера", WS_CHILD, 12, 48, 120, 18, hwnd, nullptr, nullptr, nullptr);
        g_host = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"212.22.85.14",
            WS_CHILD | ES_AUTOHSCROLL, 12, 68, 270, 26, hwnd,
            reinterpret_cast<HMENU>(ID_HOST), nullptr, nullptr);

        CreateWindowW(L"STATIC", L"RCON-порт", WS_CHILD, 296, 48, 100, 18, hwnd, nullptr, nullptr, nullptr);
        g_port = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"27000",
            WS_CHILD | ES_AUTOHSCROLL, 296, 68, 120, 26, hwnd,
            reinterpret_cast<HMENU>(ID_PORT), nullptr, nullptr);

        CreateWindowW(L"STATIC", L"RCON-пароль (не сохраняется)", WS_CHILD, 12, 104, 250, 18, hwnd, nullptr, nullptr, nullptr);
        g_password = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | ES_PASSWORD | ES_AUTOHSCROLL, 12, 124, 404, 26, hwnd,
            reinterpret_cast<HMENU>(ID_PASSWORD), nullptr, nullptr);

        g_test = CreateWindowW(L"BUTTON", L"Проверить подключение и выполнить status",
            WS_CHILD | BS_PUSHBUTTON, 12, 160, 404, 30, hwnd,
            reinterpret_cast<HMENU>(ID_TEST), nullptr, nullptr);

        g_status = CreateWindowW(L"STATIC", L"Ожидание подключения.",
            WS_CHILD, 12, 198, 404, 22, hwnd, reinterpret_cast<HMENU>(ID_STATUS), nullptr, nullptr);

        g_output = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
            12, 224, 404, 112, hwnd, reinterpret_cast<HMENU>(ID_OUTPUT), nullptr, nullptr);

        SetExpanded(false);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == ID_TOGGLE) {
            SetExpanded(!g_expanded);
            return 0;
        }
        if (LOWORD(wParam) == ID_TEST && !g_busy) {
            wchar_t host[256]{}, port[32]{}, password[512]{};
            GetWindowTextW(g_host, host, 256);
            GetWindowTextW(g_port, port, 32);
            GetWindowTextW(g_password, password, 512);

            auto* args = new std::vector<std::wstring>{
                host, port, password
            };
            g_busy = true;
            EnableWindow(g_test, FALSE);
            SetWindowTextW(g_status, L"Подключение...");
            SetWindowTextW(g_output, L"Выполняется TCP-подключение и проверка RCON...");
            std::thread([hwnd, args]() {
                RconResult r = TestRcon((*args)[0], (*args)[1], (*args)[2]);
                SecureZeroMemory((*args)[2].data(), (*args)[2].size() * sizeof(wchar_t));
                delete args;
                auto* posted = new RconResult(std::move(r));
                if (!PostMessageW(hwnd, WM_RCON_RESULT, 0, reinterpret_cast<LPARAM>(posted)))
                    delete posted;
            }).detach();
            SecureZeroMemory(password, sizeof(password));
            return 0;
        }
        break;
    case WM_RCON_RESULT: {
        auto* r = reinterpret_cast<RconResult*>(lParam);
        if (r) {
            g_busy = false;
            EnableWindow(g_test, TRUE);
            SetWindowTextW(g_status, r->success ? L"● ONLINE — RCON авторизован" : L"● OFFLINE — подключение не выполнено");
            SetWindowTextW(g_output, r->message.c_str());
            SetWindowTextW(g_toggle, r->success
                ? L"FENIX SERVER  |  RCON ONLINE"
                : L"FENIX SERVER  |  RCON OFFLINE");
            delete r;
        }
        return 0;
    }
    case WM_CLOSE:
        SetExpanded(false);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static DWORD WINAPI UiThreadProc(void*) {
    g_uiThreadId = GetCurrentThreadId();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    g_window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kClassName, L"Fenix Server Monitor", WS_POPUP | WS_CAPTION,
        0, 0, 230, 38, nullptr, nullptr, wc.hInstance, nullptr);

    if (g_window) {
        ShowWindow(g_window, SW_SHOWNOACTIVATE);
        UpdateWindow(g_window);
        MSG msg{};
        while (!g_stopping.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (IsWindow(g_window)) DestroyWindow(g_window);
    }
    UnregisterClassW(kClassName, wc.hInstance);
    return 0;
}

BOOL Wh_ModInit() {
    g_stopping.store(false);
    g_uiThread = CreateThread(nullptr, 0, UiThreadProc, nullptr, 0, nullptr);
    return g_uiThread != nullptr;
}

void Wh_ModUninit() {
    g_stopping.store(true);
    if (g_window && IsWindow(g_window))
        PostMessageW(g_window, WM_CLOSE, 0, 0);
    if (g_uiThread) {
        WaitForSingleObject(g_uiThread, 3000);
        CloseHandle(g_uiThread);
        g_uiThread = nullptr;
    }
}
