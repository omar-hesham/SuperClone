#pragma once
#include <string>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <thread>
#include <atomic>
#include <cstdint>
#include <vector>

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

    // K2 keyboard: send a single key event (type 6). androidKeyCode is an Android
    // keyCode (e.g. 66 ENTER); action 0 = down, 1 = up; meta bits: 0x1 shift,
    // 0x2 ctrl, 0x4 alt.
    bool SendKey(uint16_t androidKeyCode, uint8_t action, uint8_t meta);

    // K2 keyboard: send a Unicode text run (type 7). The utf16 string is converted
    // to UTF-8 and prefixed with a 2-byte length; the agent types it via the
    // virtual keyboard keymap (ASCII/Latin works; Arabic is deferred to clipboard).
    bool SendText(const std::wstring& utf16);

    bool IsConnected() const { return m_Connected.load(); }

    struct SendStats {
        uint64_t queued = 0;
        uint64_t sent = 0;
        uint64_t coalesced = 0;   // moves replaced by a newer move
        uint64_t dropped = 0;     // shed because the queue was full
        size_t   depth = 0;       // instantaneous
    };
    SendStats Stats() const;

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

    // Send an exact buffer over the socket under the send mutex; returns false
    // (and marks the channel disconnected) on a failed/short write. Blocking:
    // only ever called from m_SenderThread, never from a caller's thread.
    bool SendAll(const uint8_t* data, size_t len);

    // Hand a built command to the sender thread. Returns immediately - this is
    // what every public Send* entry point calls, because those are invoked from
    // the reverse video worker (the window message pump lives there) and a
    // blocking send() on a stalled adb socket would freeze decode and present.
    bool Enqueue(const uint8_t* data, size_t len, uint8_t type);
    void SenderLoop();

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

    // Outbound queue, drained by m_SenderThread. Pointer MOVE/HOVER coalesce at
    // the tail: a mouse produces far more motion than the agent can inject, and
    // only the newest position matters. DOWN/UP/CANCEL/keys/text never coalesce
    // and are never shed - dropping one of those desynchronizes gesture state on
    // the device (a DOWN with no UP leaves the tablet holding a touch).
    struct OutCommand {
        uint8_t type = 0;
        std::vector<uint8_t> bytes;
    };
    static constexpr size_t MAX_QUEUED_COMMANDS = 512;
    mutable std::mutex m_QueueMutex;
    std::condition_variable m_QueueWake;
    std::deque<OutCommand> m_Queue;
    std::thread m_SenderThread;
    std::atomic<bool> m_SenderRunning{ false };
    std::atomic<uint64_t> m_Queued{ 0 };
    std::atomic<uint64_t> m_Sent{ 0 };
    std::atomic<uint64_t> m_Coalesced{ 0 };
    std::atomic<uint64_t> m_DroppedCommands{ 0 };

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
