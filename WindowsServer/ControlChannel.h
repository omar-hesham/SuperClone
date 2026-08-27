#pragma once
#include <string>
#include <mutex>
#include <thread>
#include <atomic>
#include <cstdint>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

namespace superclone {

// PC-side control channel for the K1a persistent injection agent.
//
// Pushes the agent dex to the device, launches it as a detached shell-uid
// process, forwards a local TCP port to its abstract-namespace unix socket, and
// streams 9-byte pointer commands to it. Self-contained: does not touch the
// forward video/pen path, CaptureManager, or InputInjector.
class ControlChannel {
public:
    ControlChannel();
    ~ControlChannel();

    // adbPath : path to adb.exe
    // serial  : device serial, or "" to auto-pick the first "device"
    // dexPathOnPc : absolute path (or path relative to CWD) to classes.dex
    // Returns true when the local socket is connected and ready to SendPointer().
    bool Start(const std::wstring& adbPath, const std::string& serial,
               const std::wstring& dexPathOnPc);

    void Stop();

    // type: 0 DOWN, 1 MOVE, 2 UP, 3 HOVER, 4 CANCEL
    // nx,ny,pressure in 0..1 ; stylus selects the stylus source/tool type.
    bool SendPointer(uint8_t type, float nx, float ny, float pressure, bool stylus);

    // Send a SET_DISPLAY command (type 5) carrying the live display W/H so the
    // agent's normalized->pixel mapping tracks the current rotation. Used by the
    // rotation poller; safe to call any time after Start().
    bool SendSetDisplay(int w, int h);

    bool IsConnected() const { return m_Connected.load(); }

private:
    bool PushDex();
    bool QueryDisplaySize(int& w, int& h);
    bool QueryDisplaySizeWm(int& w, int& h);
    int QueryRotation();
    bool LaunchAgent();
    bool SetupForward(int& localPort);
    bool ConnectLocal(int localPort);
    bool DiscoverSerial();
    void RotationPoller();
    void AgentLogDrainer();

    static std::wstring Utf8ToWide(const std::string& s);
    static std::string WideToUtf8(const std::wstring& s);

    std::wstring m_AdbPath;
    std::string m_Serial;
    std::wstring m_DexPathOnPc;

    int m_DisplayW = 0;
    int m_DisplayH = 0;
    int m_DisplayRotation = 0;   // 0/1/2/3 = 0/90/180/270, from dumpsys

#ifdef _WIN32
    SOCKET m_Socket = INVALID_SOCKET;
#else
    int m_Socket = -1;
#endif
    mutable std::mutex m_SendMutex;

    // Detached agent child (the local `adb shell` client that hosts it).
    void* m_AgentProcess = nullptr;   // HANDLE on Windows
    unsigned long m_AgentPid = 0;     // DWORD on Windows
    std::thread m_AgentLogThread;
    std::atomic<bool> m_AgentRunning{ false };
#ifdef _WIN32
    void* m_AgentReadPipe = nullptr;  // HANDLE
#endif

    int m_LocalPort = 0;
    std::atomic<bool> m_Connected{ false };

    // Rotation poller: re-queries the display size and re-sends SET_DISPLAY
    // whenever it changes (tablet rotates), keeping the agent mapping live.
    std::thread m_RotationThread;
    std::atomic<bool> m_RotationRunning{ false };
    int m_LastSentW = 0;
    int m_LastSentH = 0;
};

} // namespace superclone
