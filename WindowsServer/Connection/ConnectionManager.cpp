#include "ConnectionManager.h"
#include "../StatusBoard.h"
#include "../Settings.h"
#include <algorithm>
#include <iostream>

namespace superclone {

SOCKET ConnectionManager::CreateListener(const char* bindAddr, uint16_t port, uint16_t& actualPort,
                                  bool exclusive) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    if (exclusive) {
        BOOL ex = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&ex), sizeof(ex));
    } else {
        BOOL reuse = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    }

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
                               DisplayCallback onDisplay, ReverseVideoCallback onReverseVideo,
                               ReverseControlCallback onReverseControl,
                               MirrorStatusCallback onMirrorStatus, StateCallback onState) {
    const PairingToken token = settings::PairingToken();
    if (std::all_of(token.begin(), token.end(), [](uint8_t byte) { return byte == 0; })) {
        if (onState) onState("FATAL: could not create pairing token");
        return false;
    }
    m_Config = config;
    m_OnInput = std::move(onInput);
    m_OnDisplay = std::move(onDisplay);
    m_OnReverseVideo = std::move(onReverseVideo);
    m_OnReverseControl = std::move(onReverseControl);
    m_OnMirrorStatus = std::move(onMirrorStatus);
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
    m_WifiListen = CreateListener("0.0.0.0", m_Config.wifiPort, wifiActual, /*exclusive=*/false);
    if (m_WifiListen == INVALID_SOCKET) {
        if (m_OnState) m_OnState("WARNING: cannot bind Wi-Fi listener on port " + std::to_string(m_Config.wifiPort) + " (USB only) - will keep retrying");
    }

    m_Running = true;
    m_UsbAcceptThread = std::thread(&ConnectionManager::AcceptLoop, this, m_UsbListen, TransportKind::Usb);
    if (m_WifiListen != INVALID_SOCKET) {
        m_WifiAcceptThread = std::thread(&ConnectionManager::AcceptLoop, this, m_WifiListen, TransportKind::Wifi);
    }

    // Background self-heal: if the Wi-Fi listener never came up (orphaned port
    // from a crashed server) or dies later, keep trying to rebind it.
    m_WifiRebindThread = std::thread(&ConnectionManager::WifiRebindLoop, this);

    if (m_OnState) {
        m_OnState("USB listener on 127.0.0.1:" + std::to_string(m_UsbPort) +
                  (m_WifiListen != INVALID_SOCKET ? " | Wi-Fi listener on 0.0.0.0:" + std::to_string(m_Config.wifiPort) : ""));
    }
    return true;
}

void ConnectionManager::Stop() {
    m_Running = false;
    // Let the self-heal thread exit before we touch the listener it manages,
    // so it cannot race Stop()'s socket shutdown.
    if (m_WifiRebindThread.joinable()) m_WifiRebindThread.join();

    if (m_UsbListen != INVALID_SOCKET) { closesocket(m_UsbListen); m_UsbListen = INVALID_SOCKET; }
    if (m_WifiListen != INVALID_SOCKET) { closesocket(m_WifiListen); m_WifiListen = INVALID_SOCKET; }
    if (m_UsbAcceptThread.joinable()) m_UsbAcceptThread.join();
    if (m_WifiAcceptThread.joinable()) m_WifiAcceptThread.join();

    std::vector<std::shared_ptr<ProtocolSession>> sessions;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        sessions = TakeAllLocked();
    }
    for (const auto& session : sessions) session->Close("server shutting down");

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
            // Listener socket errored while still running -> it was lost/closed.
            // Drop it so the rebind thread can revive Wi-Fi. Never do this for
            // the critical USB loopback.
            if (kind == TransportKind::Wifi) {
                std::lock_guard<std::mutex> lock(m_WifiRebindMutex);
                if (m_WifiListen == listenSocket) {
                    closesocket(listenSocket);
                    m_WifiListen = INVALID_SOCKET;
                }
            }
            return;
        }
        // Handshake off the accept thread so a stalled client can't block new
        // connections. Count it BEFORE detaching: the counter used to be
        // incremented inside the new thread, so between the detach and the
        // thread being scheduled it still read zero. Stop() waits on that
        // counter, and could therefore return - destroying this object - while
        // a handshake thread was about to start using it.
        ++m_PendingHandshakes;
        std::thread(&ConnectionManager::HandleAccepted, this, client, kind).detach();
    }
}

void ConnectionManager::WifiRebindLoop() {
    while (m_Running) {
        // Responsive sleep: ~3s total, polled in 100ms steps so Stop() is quick.
        for (int i = 0; i < 30 && m_Running.load(); ++i) Sleep(100);
        if (!m_Running.load()) break;

        // Creating a listener can block, so do it outside the lock. Holding
        // m_WifiRebindMutex across a bind meant AcceptLoop - which takes the
        // same lock to retire a dead listener - waited on it for no reason.
        {
            std::lock_guard<std::mutex> lock(m_WifiRebindMutex);
            if (m_WifiListen != INVALID_SOCKET) continue; // already up
        }

        uint16_t wifiActual = 0;
        SOCKET s = CreateListener("0.0.0.0", m_Config.wifiPort, wifiActual, /*exclusive=*/false);
        if (s == INVALID_SOCKET) continue;

        std::lock_guard<std::mutex> lock(m_WifiRebindMutex);
        // Re-check: the listener may have come back while we were binding, in
        // which case ours is the spare and has to go.
        if (m_WifiListen != INVALID_SOCKET) { closesocket(s); continue; }

        m_WifiListen = s;
        // An old accept thread (if any) has already exited by the time we get
        // here, since m_WifiListen was INVALID only because AcceptLoop retired it.
        if (m_WifiAcceptThread.joinable()) m_WifiAcceptThread.join();
        m_WifiAcceptThread = std::thread(&ConnectionManager::AcceptLoop, this, m_WifiListen, TransportKind::Wifi);
        if (m_OnState) m_OnState("Wi-Fi listener on 0.0.0.0:" + std::to_string(m_Config.wifiPort) + " (recovered)");
    }
}

void ConnectionManager::HandleAccepted(SOCKET socket, TransportKind kind) {
    // The count was taken by the accept thread before this one was detached;
    // this guard only has to release it, on every exit path.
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
    const PairingToken pairingToken = settings::PairingToken();
    if (!session->ReadServerHello(pairingToken)) {
        if (m_Running && m_OnState) m_OnState(std::string("Rejected ") + kindName + " connection (handshake failed)");
        return; // session destructor closes the socket
    }
    if (!m_Running.load()) return; // server began shutting down mid-handshake

    // Manual selector: a disabled transport is refused before it can touch the
    // active session. Deliberately silent - the tablet retries every few seconds
    // while probing, and this would otherwise spam the log.
    const int policy = m_TransportPolicy.load();
    if ((policy == 1 && kind == TransportKind::Wifi) ||
        (policy == 2 && kind == TransportKind::Usb)) {
        session->SendReject(REJECT_BUSY);
        return;
    }

    Admission admission;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        if (!m_Running.load()) return;
        admission = AdmitLocked(session);
    }
    if (!admission.accepted) {
        session->SendReject(admission.rejectReason);
        if (m_OnState) m_OnState(std::string("Rejected ") + kindName + " connection (second DeviceId)");
        return;
    }
    if (!session->SendServerHelloAck(hsWidth, hsHeight, hsFps, pairingToken)) {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        RollbackAdmissionLocked(session, admission.replaced);
        return;
    }
    if (admission.replaced) {
        admission.replaced->Close(session->Role() == SessionRole::Forward
            ? "replaced by forward reconnect" : "replaced by reverse reconnect");
    }
    if (session->Role() == SessionRole::Forward) m_NeedKeyframe = true;

    if (!m_Running.load()) {
        session->Close("server stopping");
        return;
    }
    session->Start(
        [this](const InputEvent& ev) { if (m_OnInput) m_OnInput(ev); },
        [this](uint8_t target) { if (m_OnDisplay) m_OnDisplay(target); },
        [this](uint8_t flags, uint32_t seq, const uint8_t* data, size_t len) {
            if (m_OnReverseVideo) m_OnReverseVideo(flags, seq, data, len);
        },
        [this](uint8_t reason, const std::string& detail) {
            if (m_OnReverseControl) m_OnReverseControl(reason, detail);
        },
        [this](const ProtocolSession::MirrorStatus& st) {
            if (m_OnMirrorStatus) m_OnMirrorStatus(st);
        },
        [this](std::shared_ptr<ProtocolSession> s, const std::string& reason) { OnSessionClosed(std::move(s), reason); });

    const char* roleName = session->Role() == SessionRole::Forward ? "forward" : "reverse";
    if (session->Role() == SessionRole::Forward) {
        Status().SetText(&Status().transport, kindName);
        Status().SetText(&Status().note, "");
    }
    if (m_OnState) m_OnState(std::string(roleName) + " session started over " + kindName);
}

void ConnectionManager::OnSessionClosed(std::shared_ptr<ProtocolSession> session, const std::string& reason) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        auto it = m_Sessions.find(session->Id());
        if (it != m_Sessions.end()) {
            std::shared_ptr<ProtocolSession>& slot = session->Role() == SessionRole::Forward
                ? it->second.forward : it->second.reverse;
            if (slot == session) {
                slot.reset();
                removed = true;
            }
            if (!it->second.forward && !it->second.reverse) m_Sessions.erase(it);
        }
    }
    if (removed && m_OnState) {
        m_OnState(std::string(session->Role() == SessionRole::Forward ? "Forward" : "Reverse") +
                  " session closed: " + reason);
    }
}

bool ConnectionManager::HasActiveSession() {
    std::lock_guard<std::mutex> lock(m_SessionMutex);
    const auto active = FindRoleLocked(SessionRole::Forward);
    return active && active->IsAlive();
}

bool ConnectionManager::HasReverseSession() {
    std::lock_guard<std::mutex> lock(m_SessionMutex);
    const auto active = FindRoleLocked(SessionRole::Reverse);
    return active && active->IsAlive();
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

void ConnectionManager::SetTransportPolicy(int policy) {
    m_TransportPolicy.store(policy);
    // Evict any live session the new policy forbids. The client's retry loop
    // then walks its transport list again and lands on an allowed one.
    std::vector<std::shared_ptr<ProtocolSession>> evict;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        for (auto& entry : m_Sessions) {
            auto consider = [&](std::shared_ptr<ProtocolSession>& session) {
                if (!session || !session->IsAlive()) return;
                const bool forbidden =
                    (policy == 1 && session->Kind() == TransportKind::Wifi) ||
                    (policy == 2 && session->Kind() == TransportKind::Usb);
                if (forbidden) evict.push_back(session);
            };
            consider(entry.second.forward);
            consider(entry.second.reverse);
        }
    }
    for (const auto& session : evict) session->Close("transport policy changed");
}

bool ConnectionManager::SendVideoFrame(const uint8_t* data, size_t len, uint8_t flags) {
    std::shared_ptr<ProtocolSession> active;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        active = FindRoleLocked(SessionRole::Forward);
    }
    if (!active || !active->IsAlive()) return false;
    return active->SendVideo(data, len, flags);
}

bool ConnectionManager::SendReverseControl(uint8_t cmd, const std::string& detail) {
    std::shared_ptr<ProtocolSession> active;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        active = FindRoleLocked(SessionRole::Reverse);
    }
    if (!active || !active->IsAlive()) return false;
    return active->SendReverseControl(cmd, detail);
}

bool ConnectionManager::SendMirrorRequest(uint8_t action, uint8_t source, uint8_t profile) {
    std::shared_ptr<ProtocolSession> active;
    {
        std::lock_guard<std::mutex> lock(m_SessionMutex);
        active = FindRoleLocked(SessionRole::Forward);
    }
    if (!active || !active->IsAlive()) return false;
    return active->SendMirrorRequest(action, source, profile);
}

ConnectionManager::Admission ConnectionManager::AdmitLocked(
        const std::shared_ptr<ProtocolSession>& session) {
    Admission result;
    auto it = m_Sessions.find(session->Id());
    if (!m_Sessions.empty() && it == m_Sessions.end()) {
        result.rejectReason = REJECT_SECOND_DEVICE;
        return result;
    }
    if (it == m_Sessions.end()) {
        it = m_Sessions.emplace(session->Id(), RoleSlots{}).first;
    }
    std::shared_ptr<ProtocolSession>& slot = session->Role() == SessionRole::Forward
        ? it->second.forward : it->second.reverse;
    if (slot && slot->IsAlive()) result.replaced = slot;
    slot = session;
    result.accepted = true;
    return result;
}

void ConnectionManager::RollbackAdmissionLocked(
        const std::shared_ptr<ProtocolSession>& session,
        const std::shared_ptr<ProtocolSession>& replaced) {
    auto it = m_Sessions.find(session->Id());
    if (it == m_Sessions.end()) return;
    std::shared_ptr<ProtocolSession>& slot = session->Role() == SessionRole::Forward
        ? it->second.forward : it->second.reverse;
    if (slot == session) slot = replaced && replaced->IsAlive() ? replaced : nullptr;
    if (!it->second.forward && !it->second.reverse) m_Sessions.erase(it);
}

std::shared_ptr<ProtocolSession> ConnectionManager::FindRoleLocked(SessionRole role) {
    if (m_Sessions.empty()) return nullptr;
    const RoleSlots& slots = m_Sessions.begin()->second;
    return role == SessionRole::Forward ? slots.forward : slots.reverse;
}

std::vector<std::shared_ptr<ProtocolSession>> ConnectionManager::TakeAllLocked() {
    std::vector<std::shared_ptr<ProtocolSession>> result;
    for (auto& entry : m_Sessions) {
        if (entry.second.forward) result.push_back(std::move(entry.second.forward));
        if (entry.second.reverse) result.push_back(std::move(entry.second.reverse));
    }
    m_Sessions.clear();
    return result;
}

} // namespace superclone
