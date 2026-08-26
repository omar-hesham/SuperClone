#include "ConnectionManager.h"
#include "../StatusBoard.h"
#include <iostream>

namespace superclone {

SOCKET ConnectionManager::CreateListener(const char* bindAddr, uint16_t port, uint16_t& actualPort) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    BOOL exclusive = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    inet_pton(AF_INET, bindAddr, &addr.sin_addr);
    addr.sin_port = htons(port);

    if (bind(s, reinterpret_cast<SOCKADDR*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(s);
        return INVALID_SOCKET;
    }

    sockaddr_in bound{};
    int len = sizeof(bound);
    getsockname(s, reinterpret_cast<SOCKADDR*>(&bound), &len);
    actualPort = ntohs(bound.sin_port);
    return s;
}

bool ConnectionManager::Start(const Config& config, InputCallback onInput,
                              DisplayCallback onDisplay, StateCallback onState) {
    m_Config = config;
    m_OnInput = std::move(onInput);
    m_OnDisplay = std::move(onDisplay);
    m_OnState = std::move(onState);

    // USB listener: loopback only. Preferred port first, dynamic on conflict.
    m_UsbListen = CreateListener("127.0.0.1", m_Config.usbPreferredPort, m_UsbPort);
    if (m_UsbListen == INVALID_SOCKET) {
        m_UsbListen = CreateListener("127.0.0.1", 0, m_UsbPort);
    }
    if (m_UsbListen == INVALID_SOCKET) {
        if (m_OnState) m_OnState("FATAL: cannot bind USB loopback listener");
        return false;
    }

    uint16_t wifiActual = 0;
    m_WifiListen = CreateListener("0.0.0.0", m_Config.wifiPort, wifiActual);
    if (m_WifiListen == INVALID_SOCKET) {
        if (m_OnState) m_OnState("WARNING: cannot bind Wi-Fi listener on port " + std::to_string(m_Config.wifiPort) + " (USB only)");
    }

    m_Running = true;
    m_UsbAcceptThread = std::thread(&ConnectionManager::AcceptLoop, this, m_UsbListen, TransportKind::Usb);
    if (m_WifiListen != INVALID_SOCKET) {
        m_WifiAcceptThread = std::thread(&ConnectionManager::AcceptLoop, this, m_WifiListen, TransportKind::Wifi);
    }

    if (m_OnState) {
        m_OnState("USB listener on 127.0.0.1:" + std::to_string(m_UsbPort) +
                  (m_WifiListen != INVALID_SOCKET ? " | Wi-Fi listener on 0.0.0.0:" + std::to_string(m_Config.wifiPort) : ""));
    }
    return true;
}

void ConnectionManager::Stop() {
    m_Running = false;

    if (m_UsbListen != INVALID_SOCKET) { closesocket(m_UsbListen); m_UsbListen = INVALID_SOCKET; }
    if (m_WifiListen != INVALID_SOCKET) { closesocket(m_WifiListen); m_WifiListen = INVALID_SOCKET; }
    if (m_UsbAcceptThread.joinable()) m_UsbAcceptThread.join();
    if (m_WifiAcceptThread.joinable()) m_WifiAcceptThread.join();

    std::shared_ptr<ProtocolSession> active;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        active = std::move(m_Active);
    }
    if (active) active->Close("server shutting down");

    // Drain detached handshake threads (their deadline is 5s) so none of them
    // touches this object after Stop() returns.
    for (int i = 0; i < 140 && m_PendingHandshakes.load() > 0; ++i) {
        Sleep(50);
    }
}

void ConnectionManager::AcceptLoop(SOCKET listenSocket, TransportKind kind) {
    while (m_Running) {
        sockaddr_in clientAddr{};
        int addrLen = sizeof(clientAddr);
        SOCKET client = accept(listenSocket, reinterpret_cast<SOCKADDR*>(&clientAddr), &addrLen);
        if (client == INVALID_SOCKET) {
            if (!m_Running) return;
            continue;
        }
        // Handshake off the accept thread so a stalled client can't block new connections.
        std::thread(&ConnectionManager::HandleAccepted, this, client, kind).detach();
    }
}

void ConnectionManager::HandleAccepted(SOCKET socket, TransportKind kind) {
    // Keep Stop() honest: it must not return while a detached handshake thread
    // can still touch this object.
    ++m_PendingHandshakes;
    struct PendingGuard {
        std::atomic<int>& counter;
        ~PendingGuard() { --counter; }
    } pendingGuard{ m_PendingHandshakes };

    auto session = std::make_shared<ProtocolSession>(socket, kind);
    const char* kindName = (kind == TransportKind::Usb) ? "USB" : "Wi-Fi";

    uint16_t hsWidth, hsHeight;
    uint8_t hsFps;
    {
        std::lock_guard<std::mutex> lock(m_ConfigMutex);
        hsWidth = m_Config.width;
        hsHeight = m_Config.height;
        hsFps = m_Config.fps;
    }
    if (!session->RunServerHandshake(hsWidth, hsHeight, hsFps)) {
        if (m_Running && m_OnState) m_OnState(std::string("Rejected ") + kindName + " connection (handshake failed)");
        return; // session destructor closes the socket
    }
    if (!m_Running.load()) return; // server began shutting down mid-handshake

    std::shared_ptr<ProtocolSession> replaced;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        if (!m_Running.load()) return;
        if (m_Active && m_Active->IsAlive()) {
            const bool newIsUsb = (kind == TransportKind::Usb);
            const bool activeIsUsb = (m_Active->Kind() == TransportKind::Usb);
            if (!newIsUsb && activeIsUsb) {
                // WiFi must not preempt an active USB session.
                session->SendReject(REJECT_BUSY);
                return;
            }
            // USB preempts WiFi; a same-transport connect is a reconnect.
            replaced = m_Active;
        }
        m_Active = session;
        m_NeedKeyframe = true;
    }

    if (replaced) replaced->Close("replaced by new session");

    if (!m_Running.load()) {
        session->Close("server stopping");
        return;
    }
    session->Start(
        [this](const InputEvent& ev) { if (m_OnInput) m_OnInput(ev); },
        [this](uint8_t target) { if (m_OnDisplay) m_OnDisplay(target); },
        [this](std::shared_ptr<ProtocolSession> s, const std::string& reason) { OnSessionClosed(std::move(s), reason); });

    Status().SetText(&Status().transport, kindName);
    Status().SetText(&Status().note, "");
    if (m_OnState) m_OnState(std::string("Session started over ") + kindName);
}

void ConnectionManager::OnSessionClosed(std::shared_ptr<ProtocolSession> session, const std::string& reason) {
    bool wasActive = false;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        if (m_Active == session) {
            m_Active.reset();
            wasActive = true;
        }
    }
    if (wasActive && m_OnState) m_OnState("Session closed: " + reason);
}

bool ConnectionManager::HasActiveSession() {
    std::lock_guard<std::mutex> lock(m_SessionMutex);
    return m_Active && m_Active->IsAlive();
}

bool ConnectionManager::ConsumeKeyframeRequest() {
    return m_NeedKeyframe.exchange(false);
}

void ConnectionManager::RequestKeyframe() {
    m_NeedKeyframe = true;
}

// Called when the captured display returns with different dimensions: new
// handshakes advertise the real size, so a reconnecting client letterboxes
// correctly. The active session keeps its negotiated size until it ends.
void ConnectionManager::UpdateStreamSize(uint16_t width, uint16_t height) {
    std::lock_guard<std::mutex> lock(m_ConfigMutex);
    m_Config.width = width;
    m_Config.height = height;
}

bool ConnectionManager::SendVideoFrame(const uint8_t* data, size_t len, uint8_t flags) {
    std::shared_ptr<ProtocolSession> active;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        active = m_Active;
    }
    if (!active || !active->IsAlive()) return false;
    return active->SendVideo(data, len, flags);
}

} // namespace superclone
