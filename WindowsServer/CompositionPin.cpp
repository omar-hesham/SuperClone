#include "CompositionPin.h"

namespace {
constexpr int kPinSize = 8;          // small enough to hide in a corner
constexpr BYTE kPinAlpha = 1;        // composited by DWM, invisible to Omar
// 8ms = 125Hz. NOT 16ms: the nudge rate is a hard ceiling on the whole system,
// because DWM only composes the output when something on it changes and this pin
// is that something. WM_TIMER at 16ms actually delivered ~38Hz once Windows
// coalesced it, and capture measured exactly 38/s to match. Nudging at twice the
// display rate off a high-resolution waitable timer removes us as the limiter.
constexpr LONGLONG kNudgeIntervalNs100 = -80'000;   // 8ms, relative
const wchar_t kClassName[] = L"SuperCloneCompositionPin";

LRESULT CALLBACK PinProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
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
    m_Hwnd.store(hwnd);

    // Presence alone is NOT enough - measured: a static pin left capture at 0/s.
    // DWM keeps composing only while something on the output actually changes,
    // so flip the alpha by one imperceptible step on a precise cadence. Both
    // values are invisible; the change is the entire point.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    LARGE_INTEGER due; due.QuadPart = kNudgeIntervalNs100;
    if (timer) SetWaitableTimer(timer, &due, 8 /*ms period*/, nullptr, nullptr, FALSE);

    BYTE alpha = kPinAlpha;
    MSG msg;
    while (!m_Stop.load()) {
        if (timer) WaitForSingleObject(timer, 50);
        else Sleep(8);
        alpha = (alpha == kPinAlpha) ? BYTE(kPinAlpha + 1) : kPinAlpha;
        SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { m_Stop.store(true); break; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (timer) { CancelWaitableTimer(timer); CloseHandle(timer); }
    DestroyWindow(hwnd);
    m_Hwnd.store(nullptr);
}

void CompositionPin::Stop() {
    m_Stop.store(true);
    if (m_Thread.joinable()) m_Thread.join();
}
