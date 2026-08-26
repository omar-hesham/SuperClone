#pragma once
#include "../Protocol.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <atomic>
#include <string>

namespace superclone {

// Owns the two listeners and the single active streaming session.
//   USB : 127.0.0.1:<usbPreferredPort>, falls back to a dynamic loopback port
//         (the adb reverse mapping hides the host port from the tablet).
//   WiFi: 0.0.0.0:<wifiPort>.
// Admission: USB replaces WiFi; WiFi is rejected while USB streams;
// a same-transport connect replaces the previous session (reconnect).
class ConnectionManager {
public:
    struct Config {
        uint16_t usbPreferredPort = 8080;
        uint16_t wifiPort = 8081;
        uint16_t width = 2456;   // MatePad 11.5 native panel (measured via wm size)
        uint16_t height = 1600;
        uint8_t  fps = 60;
    };

    using InputCallback = std::function<void(const InputEvent&)>;
    using DisplayCallback = std::function<void(uint8_t target)>;
    using StateCallback = std::function<void(const std::string& message)>;

    bool Start(const Config& config, InputCallback onInput,
               DisplayCallback onDisplay, StateCallback onState);
    void Stop();

    uint16_t UsbPort() const { return m_UsbPort; }
    bool HasActiveSession();
    // Encoder must send a config+IDR frame when this returns true (consumed on read).
    bool ConsumeKeyframeRequest();
    // Forces a config+IDR on the next encoded frame (e.g. display hot-plug).
    void RequestKeyframe();
    // Updates the stream dimensions advertised to NEW sessions (hot-plug:
    // the captured monitor came back with a different resolution). The active
    // session keeps its originally negotiated size until it reconnects.
    void UpdateStreamSize(uint16_t width, uint16_t height);
    bool SendVideoFrame(const uint8_t* data, size_t len, uint8_t flags);

private:
    void AcceptLoop(SOCKET listenSocket, TransportKind kind);
    void HandleAccepted(SOCKET socket, TransportKind kind);
    void OnSessionClosed(std::shared_ptr<ProtocolSession> session, const std::string& reason);
    static SOCKET CreateListener(const char* bindAddr, uint16_t port, uint16_t& actualPort);

    Config m_Config;
    std::mutex m_ConfigMutex;   // guards width/height (updated on display hot-plug)
    InputCallback m_OnInput;
    DisplayCallback m_OnDisplay;
    StateCallback m_OnState;

    SOCKET m_UsbListen = INVALID_SOCKET;
    SOCKET m_WifiListen = INVALID_SOCKET;
    uint16_t m_UsbPort = 0;
    std::thread m_UsbAcceptThread;
    std::thread m_WifiAcceptThread;

    std::mutex m_SessionMutex;
    std::shared_ptr<ProtocolSession> m_Active;
    std::atomic<bool> m_NeedKeyframe{ false };
    std::atomic<bool> m_Running{ false };
    std::atomic<int> m_PendingHandshakes{ 0 }; // detached HandleAccepted threads in flight
};

} // namespace superclone
