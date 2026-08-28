#pragma once
#include "../Protocol.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <atomic>
#include <map>
#include <string>

namespace superclone {

// Owns the two listeners and a role-aware registry for one paired tablet.
//   USB : 127.0.0.1:<usbPreferredPort>, falls back to a dynamic loopback port
//         (the adb reverse mapping hides the host port from the tablet).
//   WiFi: 0.0.0.0:<wifiPort>.
// A same-role reconnect replaces only that role; the other direction remains
// alive. A different DeviceId is rejected while either role is present.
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
    using ReverseVideoCallback = ProtocolSession::ReverseVideoCallback;
    using ReverseControlCallback = ProtocolSession::ReverseControlCallback;
    using MirrorStatusCallback = ProtocolSession::MirrorStatusCallback;
    using StateCallback = std::function<void(const std::string& message)>;

    bool Start(const Config& config, InputCallback onInput,
                DisplayCallback onDisplay, ReverseVideoCallback onReverseVideo,
                ReverseControlCallback onReverseControl, MirrorStatusCallback onMirrorStatus,
                StateCallback onState);
    void Stop();

    uint16_t UsbPort() const { return m_UsbPort; }
    bool HasActiveSession();
    bool HasReverseSession();
    // Encoder must send a config+IDR frame when this returns true (consumed on read).
    // Encoder must send a config+IDR frame when this returns true (consumed on read).
    bool ConsumeKeyframeRequest();
    // Forces a config+IDR on the next encoded frame (e.g. display hot-plug).
    void RequestKeyframe();
    // Updates the stream dimensions advertised to NEW sessions (hot-plug:
    // the captured monitor came back with a different resolution). The active
    // session keeps its originally negotiated size until it reconnects.
    void UpdateStreamSize(uint16_t width, uint16_t height);
    // 0 Auto (USB outranks Wi-Fi), 1 USB only, 2 Wi-Fi only. Enforced on new
    // admissions immediately; a running session of the now-forbidden kind is
    // closed so the client's retry lands on the allowed transport.
    void SetTransportPolicy(int policy);
    bool SendVideoFrame(const uint8_t* data, size_t len, uint8_t flags);
    bool SendReverseControl(uint8_t cmd, const std::string& detail);
    bool SendMirrorRequest(uint8_t action, uint8_t source, uint8_t profile);

private:
    struct RoleSlots {
        std::shared_ptr<ProtocolSession> forward;
        std::shared_ptr<ProtocolSession> reverse;
    };
    struct Admission {
        bool accepted = false;
        uint8_t rejectReason = REJECT_BUSY;
        std::shared_ptr<ProtocolSession> replaced;
    };

    Admission AdmitLocked(const std::shared_ptr<ProtocolSession>& session);
    void RollbackAdmissionLocked(const std::shared_ptr<ProtocolSession>& session,
                                 const std::shared_ptr<ProtocolSession>& replaced);
    std::shared_ptr<ProtocolSession> FindRoleLocked(SessionRole role);
    std::vector<std::shared_ptr<ProtocolSession>> TakeAllLocked();
    void AcceptLoop(SOCKET listenSocket, TransportKind kind);
    void HandleAccepted(SOCKET socket, TransportKind kind);
    void OnSessionClosed(std::shared_ptr<ProtocolSession> session, const std::string& reason);
    void WifiRebindLoop();
    static SOCKET CreateListener(const char* bindAddr, uint16_t port, uint16_t& actualPort,
                                 bool exclusive = true);

    Config m_Config;
    std::mutex m_ConfigMutex;   // guards width/height (updated on display hot-plug)
    InputCallback m_OnInput;
    DisplayCallback m_OnDisplay;
    ReverseVideoCallback m_OnReverseVideo;
    ReverseControlCallback m_OnReverseControl;
    MirrorStatusCallback m_OnMirrorStatus;
    StateCallback m_OnState;

    SOCKET m_UsbListen = INVALID_SOCKET;
    SOCKET m_WifiListen = INVALID_SOCKET;
    uint16_t m_UsbPort = 0;
    std::thread m_UsbAcceptThread;
    std::thread m_WifiAcceptThread;
    std::thread m_WifiRebindThread;
    std::mutex m_WifiRebindMutex; // guards m_WifiListen + m_WifiAcceptThread recreation

    std::mutex m_SessionMutex;
    std::map<DeviceId, RoleSlots> m_Sessions;
    std::atomic<bool> m_NeedKeyframe{ false };
    std::atomic<int>  m_TransportPolicy{ 0 };  // 0 Auto, 1 USB only, 2 Wi-Fi only
    std::atomic<bool> m_Running{ false };
    std::atomic<int> m_PendingHandshakes{ 0 }; // detached HandleAccepted threads in flight
};

} // namespace superclone
