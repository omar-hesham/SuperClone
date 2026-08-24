#pragma once
#include <windows.h>
#include <thread>
#include <atomic>

// The window Omar actually looks at.
//
// Runs on its own thread with its own message loop, exactly like CompositionPin,
// so the capture/encode loop in Main.cpp keeps the main thread and does not have
// to be restructured around a UI. Everything it shows comes from StatusBoard,
// and everything the user clicks goes back through StatusBoard.
class AppUi {
public:
    ~AppUi();

    // Shows the window and the tray icon. Returns false if the window class or
    // window could not be created, in which case the caller should carry on
    // headless rather than refuse to run.
    bool Start();
    void Stop();

private:
    void ThreadMain();

    std::thread m_Thread;
    std::atomic<HWND> m_Hwnd{ nullptr };
    std::atomic<bool> m_Stop{ false };
};
