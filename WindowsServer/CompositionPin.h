#pragma once
#include <windows.h>
#include <thread>
#include <atomic>

// A near-invisible topmost window parked on the captured display.
//
// Why this exists: once a DirectX app (Adobe Fresco, games, anything with a
// flip swapchain) is the only thing updating an output, Windows promotes it to
// independent flip - its swapchain scans out directly and DWM stops composing
// that display. Desktop Duplication then reports DXGI_ERROR_WAIT_TIMEOUT
// forever. Measured on Omar's virtual display: capture decayed 25 -> 43 -> 14
// -> 1.3 -> 0 frames/s while he was actively drawing, so the ink he was making
// never came back to the tablet at all.
//
// A single other visible window on the output disqualifies independent flip,
// so DWM keeps composing and duplication keeps working. Same run with the pin
// up: capture 40/s, 60fps, pen gaps 47ms -> 16ms.
class CompositionPin {
public:
    ~CompositionPin();

    // Parks the pin in the bottom-right corner of the given display rect.
    // Safe to call repeatedly; a later call moves the existing pin.
    void PinTo(LONG originX, LONG originY, UINT width, UINT height);
    void Stop();

private:
    void ThreadMain(LONG x, LONG y);

    std::thread m_Thread;
    std::atomic<HWND> m_Hwnd{ nullptr };
    std::atomic<bool> m_Stop{ false };
};
