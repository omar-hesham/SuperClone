#include "ProtocolGate.h"
#include "Encoder.h"

#include <bcrypt.h>
#include <d3d11.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <vector>

#pragma comment(lib, "Bcrypt.lib")
#pragma comment(lib, "d3d11.lib")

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
    Store16(hello.data() + 8, role == SessionRole::Reverse ? 1280 : 2456);
    Store16(hello.data() + 10, role == SessionRole::Reverse ? 720 : 1600);
    hello[12] = role == SessionRole::Reverse ? 30 : 60;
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

double P90Ms(std::vector<uint64_t> samples) {
    if (samples.empty()) return 0.0;
    std::sort(samples.begin(), samples.end());
    const size_t index = size_t((samples.size() - 1) * 0.90 + 0.5);
    return samples[std::min(index, samples.size() - 1)] / 1000.0;
}

} // namespace

ProtocolGate::~ProtocolGate() {
    Stop();
}

bool ProtocolGate::Start(
        uint16_t usbPort, unsigned durationSeconds, SinkStatsProvider sinkStats) {
    if (m_Thread.joinable() || durationSeconds == 0 || !sinkStats) return false;
    m_RunWorkers = true;
    m_Finished = false;
    m_Passed = false;
    m_ReverseFrames = 0;
    m_ReverseBytes = 0;
    m_ForwardInputs = 0;
    m_LastInputTick = 0;
    m_WorstInputGapMs = 0;
    {
        std::lock_guard<std::mutex> lock(m_EncodeMutex);
        m_ForwardEncodeSamplesUs.clear();
    }
    m_Thread = std::thread(&ProtocolGate::Run, this, usbPort, durationSeconds, std::move(sinkStats));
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
    const uint64_t now = GetTickCount64();
    const uint64_t previous = m_LastInputTick.exchange(now);
    if (previous && now >= previous) {
        const uint64_t gap = now - previous;
        uint64_t observed = m_WorstInputGapMs.load();
        while (gap > observed && !m_WorstInputGapMs.compare_exchange_weak(observed, gap)) {}
    }
    ++m_ForwardInputs;
}

void ProtocolGate::RecordForwardEncodeSample(uint64_t microseconds) {
    std::lock_guard<std::mutex> lock(m_EncodeMutex);
    m_ForwardEncodeSamplesUs.push_back(microseconds);
}

void ProtocolGate::Run(
        uint16_t usbPort, unsigned durationSeconds, SinkStatsProvider sinkStats) {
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
    struct GateAccessUnit {
        std::vector<uint8_t> data;
        uint8_t flags = 0;
    };
    std::vector<GateAccessUnit> encodedLoop;
    ID3D11Device* encodeDevice = nullptr;
    ID3D11DeviceContext* encodeContext = nullptr;
    ID3D11Texture2D* encodeTexture = nullptr;
    Encoder reverseEncoder;
    bool reverseEncoderReady = false;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL actual{};
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        &encodeDevice, &actual, &encodeContext);
    constexpr UINT width = 1280, height = 720;
    if (SUCCEEDED(hr)) {
        std::vector<uint32_t> pixels(size_t(width) * height, 0xFF182848u);
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                if (((x / 32) + (y / 32)) & 1) pixels[size_t(y) * width + x] = 0xFF4870A0u;
            }
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        D3D11_SUBRESOURCE_DATA initial{};
        initial.pSysMem = pixels.data();
        initial.SysMemPitch = width * sizeof(uint32_t);
        hr = encodeDevice->CreateTexture2D(&desc, &initial, &encodeTexture);
        if (SUCCEEDED(hr)) {
            reverseEncoderReady = reverseEncoder.Initialize(
                encodeDevice, width, height, width, height, 30, 6'000'000, Encoder::Pref::Auto);
        }
    }
    std::cout << "[reverse-gate] reverse production encoder="
              << (reverseEncoderReady ? "ready" : "unavailable") << std::endl;

    // Produce a real two-second H.264 GOP before the timed run, then replay it
    // from its config+IDR boundary. This exercises the production encoder and
    // the real decoder while avoiding a second PC encoder during the forward
    // latency measurement (the deployed reverse encoder lives on Android).
    int encodeMisses = 0;
    for (int attempt = 0; reverseEncoderReady && attempt < 240 && encodedLoop.size() < 60; ++attempt) {
        std::vector<uint8_t> encoded;
        bool keyframe = false;
        const bool accepted = reverseEncoder.EncodeFrame(
            encodeTexture, encodedLoop.empty(), encoded, keyframe, nullptr);
        if (!accepted) {
            if (++encodeMisses > 12) reverseEncoderReady = false;
            continue;
        }
        encodeMisses = 0;
        if (encoded.empty()) continue;
        if (encodedLoop.empty() && !keyframe) continue;
        encodedLoop.push_back(GateAccessUnit{
            std::move(encoded), uint8_t(keyframe ? FLAG_VIDEO_CONFIG : 0)
        });
    }
    reverseEncoder.Cleanup();
    if (encodeTexture) encodeTexture->Release();
    if (encodeContext) encodeContext->Release();
    if (encodeDevice) encodeDevice->Release();
    reverseEncoderReady = reverseEncoderReady && encodedLoop.size() >= 30 &&
                          (encodedLoop.front().flags & FLAG_VIDEO_CONFIG) != 0;
    std::cout << "[reverse-gate] production H.264 loop AUs=" << encodedLoop.size()
              << " bootstrap=" << (!encodedLoop.empty() &&
                   (encodedLoop.front().flags & FLAG_VIDEO_CONFIG) != 0) << std::endl;

    SOCKET forward = OpenSession(usbPort, SessionRole::Forward, deviceId, 3);
    SOCKET reverse = OpenSession(usbPort, SessionRole::Reverse, deviceId, 4);
    const bool secondDeviceRejected = forward != INVALID_SOCKET && reverse != INVALID_SOCKET &&
                                      ProbeSecondDeviceReject(usbPort, otherId);
    std::cout << "[reverse-gate] preflight legacy-reject=" << legacyRejected
              << " forward-0x11-close=" << wrongRoleClosed
              << " second-device-reject=" << secondDeviceRejected
              << " forward=" << (forward != INVALID_SOCKET)
              << " reverse=" << (reverse != INVALID_SOCKET) << std::endl;
    if (forward == INVALID_SOCKET || reverse == INVALID_SOCKET || !reverseEncoderReady) {
        if (forward != INVALID_SOCKET) closesocket(forward);
        if (reverse != INVALID_SOCKET) closesocket(reverse);
        m_RunWorkers = false;
        m_Finished = true;
        return;
    }

    m_ForwardInputs = 0;
    m_LastInputTick = 0;
    m_WorstInputGapMs = 0;
    {
        std::lock_guard<std::mutex> lock(m_EncodeMutex);
        m_ForwardEncodeSamplesUs.clear();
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
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        uint8_t payload[INPUT_PAYLOAD_SIZE]{};
        payload[0] = ACTION_HOVER;
        StoreFloat(payload + 2, 0.5f);
        StoreFloat(payload + 6, 0.5f);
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

    uint32_t reverseSequence = 0;
    uint64_t reverseSentFrames = 0;
    uint64_t reverseSentBytes = 0;
    bool reverseHealthy = reverseEncoderReady;
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(durationSeconds);
    auto nextReverse = started;
    auto nextReport = started + std::chrono::seconds(5);
    uint64_t lastForwardFrames = 0, lastPresented = 0, lastInputs = 0;
    size_t loopIndex = 0;
    while (m_RunWorkers && reverseHealthy && std::chrono::steady_clock::now() < deadline) {
        const GateAccessUnit& encoded = encodedLoop[loopIndex];
        if (!SendFrame(reverse, MSG_REV_VIDEO_FRAME, encoded.flags,
                       reverseSequence++, encoded.data.data(), encoded.data.size())) {
            reverseHealthy = false;
            break;
        }
        ++reverseSentFrames;
        reverseSentBytes += encoded.data.size();
        loopIndex = (loopIndex + 1) % encodedLoop.size();
        nextReverse += std::chrono::microseconds(1'000'000 / 30);
        std::this_thread::sleep_until(nextReverse);
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextReport) {
            const ReverseGateSinkStats sink = sinkStats();
            const uint64_t ff = forwardFrames.load();
            const uint64_t pi = m_ForwardInputs.load();
            std::cout << "[reverse-gate] elapsed="
                      << std::chrono::duration_cast<std::chrono::seconds>(now - started).count()
                      << "s forward=" << (ff - lastForwardFrames) / 5.0 << "fps"
                      << " reverse-present=" << (sink.presented - lastPresented) / 5.0 << "fps"
                      << " pen=" << (pi - lastInputs) / 5.0 << "samples/s"
                      << " decoder-errors=" << sink.decoderErrors << std::endl;
            lastForwardFrames = ff;
            lastPresented = sink.presented;
            lastInputs = pi;
            nextReport += std::chrono::seconds(5);
        }
    }

    const auto stopped = std::chrono::steady_clock::now();
    m_RunWorkers = false;
    if (penWriter.joinable()) penWriter.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    shutdown(forward, SD_BOTH);
    shutdown(reverse, SD_BOTH);
    if (forwardReader.joinable()) forwardReader.join();
    closesocket(forward);
    closesocket(reverse);

    const double elapsed = std::chrono::duration<double>(stopped - started).count();
    const double reverseMbit = elapsed > 0 ? reverseSentBytes * 8.0 / elapsed / 1e6 : 0.0;
    const double forwardFps = elapsed > 0 ? forwardFrames.load() / elapsed : 0.0;
    const double penRate = elapsed > 0 ? m_ForwardInputs.load() / elapsed : 0.0;
    std::vector<uint64_t> forwardEncodeSamples;
    {
        std::lock_guard<std::mutex> lock(m_EncodeMutex);
        forwardEncodeSamples = m_ForwardEncodeSamplesUs;
    }
    const double forwardEncodeP90 = P90Ms(std::move(forwardEncodeSamples));
    const ReverseGateSinkStats sink = sinkStats();
    const bool durationMet = elapsed + 0.25 >= durationSeconds;
    const bool allPenDelivered = m_ForwardInputs.load() == penSent.load();
    const bool receiverKeptUp = m_ReverseFrames.load() >= reverseSentFrames * 95 / 100;
    const bool presentedAdvanced = sink.presented >= std::max<uint64_t>(30, reverseSentFrames / 2);
    const bool passed = legacyRejected && wrongRoleClosed && secondDeviceRejected &&
        durationMet && forwardHealthy && reverseHealthy && forwardFrames.load() > 0 &&
        reverseSentFrames >= uint64_t(durationSeconds) * 20 && receiverKeptUp &&
        presentedAdvanced && sink.decoderErrors == 0 && sink.presentationErrors == 0 &&
        penRate >= 235.0 && allPenDelivered &&
        forwardEncodeP90 > 0.0 && forwardEncodeP90 <= 4.0;
    m_Passed = passed;

    std::cout << "[reverse-gate-final] " << (passed ? "PASS" : "FAIL")
              << " duration=" << elapsed << "s"
              << " forward=" << forwardFps << "fps/"
              << (elapsed > 0 ? forwardBytes.load() * 8.0 / elapsed / 1e6 : 0.0) << "Mbit/s"
              << " encoder-p90=" << forwardEncodeP90 << "ms"
              << " reverse=" << reverseMbit << "Mbit/s sent=" << reverseSentFrames
              << " received=" << m_ReverseFrames.load()
              << " decoded=" << sink.decoded << " presented=" << sink.presented
              << " decoder-errors=" << sink.decoderErrors
              << " presentation-errors=" << sink.presentationErrors
              << " pen=" << penRate << "samples/s worst-gap=" << m_WorstInputGapMs.load() << "ms"
              << " delivered=" << m_ForwardInputs.load() << "/sent=" << penSent.load()
              << " all-delivered=" << allPenDelivered << std::endl;
    m_Finished = true;
}

} // namespace superclone
