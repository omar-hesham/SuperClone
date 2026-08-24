#include "AppUi.h"
#include "StatusBoard.h"

#include <shellapi.h>
#include <string>
#include <cstdio>

#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "User32.lib")
#pragma comment(lib, "Gdi32.lib")

StatusBoard& Status() {
    static StatusBoard board;
    return board;
}

namespace {

const wchar_t kClass[] = L"SuperCloneAppWindow";
constexpr UINT kTrayMsg = WM_APP + 1;
constexpr UINT kTrayId = 1;
constexpr UINT kTimerId = 1;

constexpr int kIdPause = 101;
constexpr int kIdHide = 102;
constexpr int kMenuShow = 201;
constexpr int kMenuPause = 202;
constexpr int kMenuQuit = 203;

HFONT g_Font = nullptr;
HFONT g_FontBig = nullptr;
HWND  g_Pause = nullptr;
NOTIFYICONDATAW g_Tray{};

std::wstring Widen(const std::string& s) {
    if (s.empty()) return L"";
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

void AddTray(HWND hwnd) {
    g_Tray = {};
    g_Tray.cbSize = sizeof(g_Tray);
    g_Tray.hWnd = hwnd;
    g_Tray.uID = kTrayId;
    g_Tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_Tray.uCallbackMessage = kTrayMsg;
    g_Tray.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g_Tray.szTip, L"SuperClone");
    Shell_NotifyIconW(NIM_ADD, &g_Tray);
}

void UpdateTrayTip(const std::wstring& tip) {
    g_Tray.uFlags = NIF_TIP;
    wcsncpy_s(g_Tray.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &g_Tray);
}

void ShowTrayMenu(HWND hwnd) {
    POINT pt;
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kMenuShow, L"Show window");
    AppendMenuW(menu, MF_STRING, kMenuPause,
                Status().pauseRequested.load() ? L"Resume streaming" : L"Pause streaming");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuQuit, L"Quit SuperClone");
    // Required, or the menu refuses to close when the user clicks elsewhere.
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

void DrawStatus(HWND hwnd, HDC dc) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    FillRect(dc, &rc, CreateSolidBrush(RGB(24, 26, 30)));
    SetBkMode(dc, TRANSPARENT);

    StatusBoard& s = Status();
    const bool connected = s.clientConnected.load();
    const bool paused = s.pauseRequested.load();

    // Headline: the one thing worth reading from across the room.
    SelectObject(dc, g_FontBig);
    SetTextColor(dc, connected ? (paused ? RGB(230, 180, 60) : RGB(90, 210, 120))
                               : RGB(190, 90, 90));
    const wchar_t* headline = !connected ? L"Waiting for the tablet"
                                         : (paused ? L"Paused" : L"Connected");
    TextOutW(dc, 24, 20, headline, int(wcslen(headline)));

    SelectObject(dc, g_Font);
    SetTextColor(dc, RGB(215, 220, 228));

    int y = 68;
    auto line = [&](const std::wstring& label, const std::wstring& value) {
        SetTextColor(dc, RGB(140, 148, 160));
        TextOutW(dc, 24, y, label.c_str(), int(label.size()));
        SetTextColor(dc, RGB(225, 230, 238));
        TextOutW(dc, 150, y, value.c_str(), int(value.size()));
        y += 26;
    };

    wchar_t buf[160];

    const std::string transport = s.GetText(&s.transport);
    line(L"Connection", transport.empty() ? L"-" : Widen(transport));

    const std::string disp = s.GetText(&s.displayName);
    swprintf_s(buf, L"%s  %u x %u", disp.empty() ? L"-" : Widen(disp).c_str(),
               s.width.load(), s.height.load());
    line(L"Display", buf);

    const std::string enc = s.GetText(&s.encoderName);
    line(L"Encoder", enc.empty() ? L"-" : Widen(enc));

    if (connected && !paused) {
        swprintf_s(buf, L"%.0f fps   %.1f Mbit/s   encode %.1f ms",
                   s.fps.load(), s.mbits.load(), s.encodeMs.load());
    } else {
        swprintf_s(buf, L"-");
    }
    line(L"Live", buf);

    const std::string note = s.GetText(&s.note);
    if (!note.empty()) {
        SetTextColor(dc, RGB(150, 158, 172));
        const std::wstring w = Widen(note);
        TextOutW(dc, 24, y + 10, w.c_str(), int(w.size()));
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_Font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                             0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        g_FontBig = CreateFontW(-26, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                                0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        g_Pause = CreateWindowW(L"BUTTON", L"Pause streaming",
                                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                24, 232, 160, 32, hwnd, HMENU(kIdPause), nullptr, nullptr);
        HWND hide = CreateWindowW(L"BUTTON", L"Hide to tray",
                                  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                  196, 232, 130, 32, hwnd, HMENU(kIdHide), nullptr, nullptr);
        SendMessageW(g_Pause, WM_SETFONT, WPARAM(g_Font), TRUE);
        SendMessageW(hide, WM_SETFONT, WPARAM(g_Font), TRUE);
        AddTray(hwnd);
        SetTimer(hwnd, kTimerId, 500, nullptr);
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id == kIdPause || id == kMenuPause) {
            const bool now = !Status().pauseRequested.load();
            Status().pauseRequested.store(now);
            SetWindowTextW(g_Pause, now ? L"Resume streaming" : L"Pause streaming");
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (id == kIdHide) {
            ShowWindow(hwnd, SW_HIDE);
        } else if (id == kMenuShow) {
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        } else if (id == kMenuQuit) {
            Status().quitRequested.store(true);
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    }
    case kTrayMsg:
        if (LOWORD(lp) == WM_RBUTTONUP) ShowTrayMenu(hwnd);
        else if (LOWORD(lp) == WM_LBUTTONDBLCLK) {
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        }
        return 0;
    case WM_TIMER: {
        InvalidateRect(hwnd, nullptr, FALSE);
        StatusBoard& s = Status();
        wchar_t tip[128];
        if (!s.clientConnected.load()) wcscpy_s(tip, L"SuperClone - waiting for the tablet");
        else if (s.pauseRequested.load()) wcscpy_s(tip, L"SuperClone - paused");
        else swprintf_s(tip, L"SuperClone - %.0f fps", s.fps.load());
        UpdateTrayTip(tip);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        DrawStatus(hwnd, dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;   // painted in WM_PAINT; erasing here just flickers
    case WM_CLOSE:
        // Closing the window hides it. Quitting is an explicit choice from the
        // tray menu, so a stray click never kills a running session.
        if (!Status().quitRequested.load()) {
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kTimerId);
        Shell_NotifyIconW(NIM_DELETE, &g_Tray);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

AppUi::~AppUi() { Stop(); }

bool AppUi::Start() {
    m_Thread = std::thread([this]() { ThreadMain(); });
    for (int i = 0; i < 200 && !m_Hwnd.load() && !m_Stop.load(); ++i) Sleep(5);
    return m_Hwnd.load() != nullptr;
}

void AppUi::ThreadMain() {
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0, kClass, L"SuperClone",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 460, 340,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { m_Stop.store(true); return; }

    ShowWindow(hwnd, SW_SHOW);
    m_Hwnd.store(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    m_Hwnd.store(nullptr);
}

void AppUi::Stop() {
    if (HWND hwnd = m_Hwnd.load()) {
        Status().quitRequested.store(true);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    if (m_Thread.joinable()) m_Thread.join();
}
