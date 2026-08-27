#include "ProtocolGate.h"

#include <bcrypt.h>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <vector>

#pragma comment(lib, "Bcrypt.lib")

namespace superclone {
namespace {

void Store16(uint8_t* p, uint16_t value) {
    p[0] = uint8_t(value >> 8); p[1] = uint8_t(value);
}

void Store32(uint8_t* p, uint32_t value) {
    p[0] = uint8_t(value >> 24); p[1] = uint8_t(value >> 16);
    p[2] = uint8_t(value >> 8); p[3] = uint8_t(value);
}

void Store64(uint8_t* p, uint64_t value) {
    Store32(p, uint32_t(value >> 32));
    Store32(p + 4, uint32_t(value));
}

void StoreFloat(uint8_t* p, float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    Store32(p, bits);
}

bool SendFrame(SOCKET socket, uint8_t type, uint8_t flags, uint32_t seq,
               const uint8_t* payload, size_t len) {
    uint8_t header[10];
    Store32(header, uint32_t(len) + FRAME_HEADER_TAIL);
    header[4] = type;
    header[5] = flags;
    Store32(header + 6, seq);
    return SendAll(socket, header, sizeof(header)) &&
           (len == 0 || SendAll(socket, payload, len));
}

SOCKET ConnectLoopback(uint16_t port) {
    SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket == INVALID_SOCKET) return INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (connect(socket, reinterpret_cast<SOCKADDR*>(&address), sizeof(address)) == SOCKET_ERROR) {
        closesocket(socket);
        return INVALID_SOCKET;
    }
    BOOL noDelay = TRUE;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
    DWORD timeout = 3000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    return socket;
}

bool ReceiveReject(SOCKET socket, uint8_t expectedReason) {
    FrameHeader header;
    std::vector<uint8_t> payload;
    return RecvFrame(socket, header, payload) && header.type == MSG_REJECT &&
           payload.size() == 1 && payload[0] == expectedReason;
}

bool SendHello(SOCKET socket, uint8_t major, SessionRole role,
               const DeviceId& id, uint64_t epoch) {
    std::vector<uint8_t> hello(major == PROTO_VER_MAJOR ? HELLO_PAYLOAD_SIZE : 16, 0);
    Store32(hello.data(), PROTO_MAGIC);
    hello[4] = major;
    hello[5] = 0;
    hello[6] = uint8_t(role);
    hello[7] = CODEC_AVC;
    Store16(hello.data() + 8, 2456);
    Store16(hello.data() + 10, 1600);
    hello[12] = 60;
    if (hello.size() == HELLO_PAYLOAD_SIZE) {
        std::copy(id.begin(), id.end(), hello.begin() + 16);
        Store64(hello.data() + 32, epoch);
    }
    return SendFrame(socket, MSG_HELLO, 0, 0, hello.data(), hello.size());
}

bool ReceiveAck(SOCKET socket) {
    FrameHeader header;
    std::vector<uint8_t> payload;
    return RecvFrame(socket, header, payload) && header.type == MSG_HELLO_ACK &&
           payload.size() == HELLO_ACK_PAYLOAD_SIZE && payload[0] == PROTO_VER_MAJOR;
}

SOCKET OpenSession(uint16_t port, SessionRole role, const DeviceId& id, uint64_t epoch) {
    SOCKET socket = ConnectLoopback(port);
    if (socket == INVALID_SOCKET || !SendHello(socket, PROTO_VER_MAJOR, role, id, epoch) ||
        !ReceiveAck(socket)) {
        if (socket != INVALID_SOCKET) closesocket(socket);
        return INVALID_SOCKET;
    }
    DWORD timeout = 0;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    return socket;
}

bool ProbeLegacyReject(uint16_t port, const DeviceId& id) {
    SOCKET socket = ConnectLoopback(port);
    if (socket == INVALID_SOCKET) return false;
    const bool passed = SendHello(socket, 1, SessionRole::Forward, id, 1) &&
                        ReceiveReject(socket, REJECT_VERSION_MISMATCH);
    closesocket(socket);
    return passed;
}

bool ProbeForwardRejectsReverseFrame(uint16_t port, const DeviceId& id) {
    SOCKET socket = OpenSession(port, SessionRole::Forward, id, 2);
    if (socket == INVALID_SOCKET) return false;
    const uint8_t payload = 0;
    if (!SendFrame(socket, MSG_REV_VIDEO_FRAME, 0, 0, &payload, 1)) {
        closesocket(socket);
        return false;
    }
    FrameHeader header;
    std::vector<uint8_t> received;
    const bool closedByServer = !RecvFrame(socket, header, received);
    closesocket(socket);
    return closedByServer;
}

bool ProbeSecondDeviceReject(uint16_t port, const DeviceId& otherId) {
    SOCKET socket = ConnectLoopback(port);
    if (socket == INVALID_SOCKET) return false;
    const bool passed = SendHello(socket, PROTO_VER_MAJOR, SessionRole::Forward, otherId, 5) &&
                        ReceiveReject(socket, REJECT_SECOND_DEVICE);
    closesocket(socket);
    return passed;
}

} // namespace

ProtocolGate::~ProtocolGate() {
    Stop();
}

bool ProtocolGate::Start(uint16_t usbPort, unsigned durationSeconds) {
    if (m_Thread.joinable() || durationSeconds == 0) return false;
    m_RunWorkers = true;
    m_Thread = std::thread(&ProtocolGate::Run, this, usbPort, durationSeconds);
    return true;
}

void ProtocolGate::Stop() {
    m_RunWorkers = false;
    if (m_Thread.joinable()) m_Thread.join();
}

void ProtocolGate::RecordReverseFrame(size_t len) {
    ++m_ReverseFrames;
    m_ReverseBytes += len;
}

void ProtocolGate::RecordForwardInput() {
    ++m_ForwardInputs;
}

void ProtocolGate::Run(uint16_t usbPort, unsigned durationSeconds) {
    DeviceId deviceId{};
    DeviceId otherId{};
    if (BCryptGenRandom(nullptr, deviceId.data(), ULONG(deviceId.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0 ||
        BCryptGenRandom(nullptr, otherId.data(), ULONG(otherId.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        std::cerr << "[reverse-gate-final] FAIL random DeviceId generation" << std::endl;
        m_RunWorkers = false;
        m_Finished = true;
        return;
    }

    const bool legacyRejected = ProbeLegacyReject(usbPort, deviceId);
    const bool wrongRoleClosed = ProbeForwardRejectsReverseFrame(usbPort, deviceId);
    SOCKET forward = OpenSession(usbPort, SessionRole::Forward, deviceId, 3);
    SOCKET reverse = OpenSession(usbPort, SessionRole::Reverse, deviceId, 4);
    const bool secondDeviceRejected = forward != INVALID_SOCKET && reverse != INVALID_SOCKET &&
                                      ProbeSecondDeviceReject(usbPort, otherId);

    std::cout << "[reverse-gate] preflight legacy-reject=" << legacyRejected
              << " forward-0x11-close=" << wrongRoleClosed
              << " second-device-reject=" << secondDeviceRejected
              << " forward=" << (forward != INVALID_SOCKET)
              << " reverse=" << (reverse != INVALID_SOCKET) << std::endl;

    if (forward == INVALID_SOCKET || reverse == INVALID_SOCKET) {
        if (forward != INVALID_SOCKET) closesocket(forward);
        if (reverse != INVALID_SOCKET) closesocket(reverse);
        m_RunWorkers = false;
        m_Finished = true;
        return;
    }

    std::atomic<uint64_t> forwardFrames{ 0 };
    std::atomic<uint64_t> forwardBytes{ 0 };
    std::atomic<uint64_t> penSent{ 0 };
    std::atomic<bool> forwardHealthy{ true };

    std::thread forwardReader([&] {
        FrameHeader header;
        std::vector<uint8_t> payload;
        while (m_RunWorkers && RecvFrame(forward, header, payload)) {
            if (header.type == MSG_VIDEO_FRAME) {
                ++forwardFrames;
                forwardBytes += payload.size();
            } else if (header.type == MSG_PING) {
                if (!SendFrame(forward, MSG_PONG, 0, 0, payload.data(), payload.size())) break;
            } else if (header.type == MSG_REJECT || header.type == MSG_DISCONNECT) {
                break;
            }
        }
        if (m_RunWorkers) forwardHealthy = false;
    });

    std::thread penWriter([&] {
        uint8_t payload[INPUT_PAYLOAD_SIZE]{};
        payload[0] = ACTION_HOVER;
        StoreFloat(payload + 2, 0.5f);
        StoreFloat(payload + 6, 0.5f);
        StoreFloat(payload + 10, 0.0f);
        auto next = std::chrono::steady_clock::now();
        while (m_RunWorkers) {
            if (!SendFrame(forward, MSG_INPUT_EVENT, 0, 0, payload, sizeof(payload))) {
                forwardHealthy = false;
                break;
            }
            ++penSent;
            next += std::chrono::microseconds(1'000'000 / 240);
            std::this_thread::sleep_until(next);
        }
    });

    constexpr size_t kReversePayloadBytes = 32 * 1024;
    std::vector<uint8_t> reversePayload(kReversePayloadBytes, 0xA5);
    std::memcpy(reversePayload.data(), "SCLNREV8", 8);
    uint32_t reverseSeq = 0;
    uint64_t reverseSentBytes = 0;
    bool reverseHealthy = true;
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(durationSeconds);
    auto nextReverse = started;
    auto nextReport = started + std::chrono::seconds(5);
    uint64_t lastForwardFrames = 0, lastReverseBytes = 0, lastInputs = 0;

    while (m_RunWorkers && std::chrono::steady_clock::now() < deadline) {
        if (!SendFrame(reverse, MSG_REV_VIDEO_FRAME, FLAG_VIDEO_SYNTHETIC,
                       reverseSeq++, reversePayload.data(), reversePayload.size())) {
            reverseHealthy = false;
            break;
        }
        reverseSentBytes += reversePayload.size();
        nextReverse += std::chrono::microseconds(32'768); // 32 KiB at 8 Mbit/s
        std::this_thread::sleep_until(nextReverse);

        const auto now = std::chrono::steady_clock::now();
        if (now >= nextReport) {
            const uint64_t ff = forwardFrames.load();
            const uint64_t rb = m_ReverseBytes.load();
            const uint64_t pi = m_ForwardInputs.load();
            std::cout << "[reverse-gate] elapsed="
                      << std::chrono::duration_cast<std::chrono::seconds>(now - started).count()
                      << "s forward=" << (ff - lastForwardFrames) / 5.0 << "fps"
                      << " reverse=" << (rb - lastReverseBytes) * 8.0 / 5.0 / 1e6 << "Mbit/s"
                      << " pen=" << (pi - lastInputs) / 5.0 << "samples/s" << std::endl;
            lastForwardFrames = ff;
            lastReverseBytes = rb;
            lastInputs = pi;
            nextReport += std::chrono::seconds(5);
        }
    }

    const auto stopped = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    m_RunWorkers = false;
    shutdown(forward, SD_BOTH);
    shutdown(reverse, SD_BOTH);
    if (penWriter.joinable()) penWriter.join();
    if (forwardReader.joinable()) forwardReader.join();
    closesocket(forward);
    closesocket(reverse);

    const double elapsed = std::chrono::duration<double>(stopped - started).count();
    const double reverseMbit = elapsed > 0 ? m_ReverseBytes.load() * 8.0 / elapsed / 1e6 : 0.0;
    const double forwardFps = elapsed > 0 ? forwardFrames.load() / elapsed : 0.0;
    const double penRate = elapsed > 0 ? m_ForwardInputs.load() / elapsed : 0.0;
    const bool durationMet = elapsed + 0.25 >= durationSeconds;
    const bool receiveKeptUp = m_ReverseBytes.load() >= reverseSentBytes * 95 / 100;
    const bool passed = legacyRejected && wrongRoleClosed && secondDeviceRejected &&
        durationMet && forwardHealthy && reverseHealthy && forwardFrames.load() > 0 &&
        reverseMbit >= 7.5 && reverseMbit <= 8.5 && penRate >= 220.0 && receiveKeptUp;
    m_Passed = passed;

    std::cout << "[reverse-gate-final] " << (passed ? "PASS" : "FAIL")
              << " duration=" << elapsed << "s"
              << " forward=" << forwardFps << "fps/" << forwardBytes.load() * 8.0 / elapsed / 1e6 << "Mbit/s"
              << " reverse=" << reverseMbit << "Mbit/s frames=" << m_ReverseFrames.load()
              << " pen=" << penRate << "samples/s"
              << " received=" << m_ForwardInputs.load() << "/sent=" << penSent.load()
              << " receive-kept-up=" << receiveKeptUp << std::endl;
    m_Finished = true;
}

} // namespace superclone
