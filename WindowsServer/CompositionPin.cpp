#include "CompositionPin.h"

namespace {
constexpr int kPinSize = 8;          // small enough to hide in a corner
constexpr BYTE kPinAlpha = 1;        // composited by DWM, invisible to Omar
constexpr UINT kNudgeTimer = 1;
constexpr UINT kNudgeMs = 16;        // ~60Hz: matches what actually worked
const wchar_t kClassName[] = L"SuperCloneCompositionPin";

LRESULT CALLBACK PinProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    if (msg == WM_TIMER && wp == kNudgeTimer) {
        // Presence alone was NOT enough - measured: a static pin left capture
        // at 0/s. DWM only keeps composing while something on the output
        // actually changes, so flip the alpha by one step every frame. The two
        // values are both invisible; the change is the point.
        static BYTE alpha = kPinAlpha;
        alpha = (alpha == kPinAlpha) ? BYTE(kPinAlpha + 1) : kPinAlpha;
        SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace

CompositionPin::~CompositionPin() { Stop(); }

void CompositionPin::PinTo(LONG originX, LONG originY, UINT width, UINT height) {
    const LONG x = originX + LONG(width) - kPinSize;
    const LONG y = originY + LONG(height) - kPinSize;

    if (HWND existing = m_Hwnd.load()) {
        SetWindowPos(existing, HWND_TOPMOST, x, y, kPinSize, kPinSize,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return;
    }

    m_Thread = std::thread([this, x, y]() { ThreadMain(x, y); });

    // The window must exist before the caller starts capturing, or the first
    // seconds of the session run with duplication already blind.
    for (int i = 0; i < 100 && !m_Hwnd.load(); ++i) Sleep(5);
}

void CompositionPin::ThreadMain(LONG x, LONG y) {
    m_ThreadId = GetCurrentThreadId();

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = PinProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);   // benign failure if a prior session registered it

    // TRANSPARENT + NOACTIVATE so it can never swallow a pen sample or steal
    // focus; TOOLWINDOW keeps it out of Alt-Tab.
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kClassName, L"", WS_POPUP,
        x, y, kPinSize, kPinSize,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return;

    SetLayeredWindowAttributes(hwnd, 0, kPinAlpha, LWA_ALPHA);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetTimer(hwnd, kNudgeTimer, kNudgeMs, nullptr);
    m_Hwnd.store(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    m_Hwnd.store(nullptr);
}

void CompositionPin::Stop() {
    if (HWND hwnd = m_Hwnd.load()) PostMessageW(hwnd, WM_CLOSE, 0, 0);
    else if (m_ThreadId) PostThreadMessageW(m_ThreadId, WM_QUIT, 0, 0);
    if (m_Thread.joinable()) m_Thread.join();
}
