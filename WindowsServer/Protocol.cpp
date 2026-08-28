#include "Protocol.h"
#include <algorithm>
#include <iostream>
#include <cstring>

#pragma comment(lib, "Ws2_32.lib")

namespace superclone {

uint8_t g_ServerCodec = CODEC_AVC;

static inline void Store32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
static inline uint32_t Load32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
static inline uint64_t Load64(const uint8_t* p) {
    return (uint64_t(Load32(p)) << 32) | Load32(p + 4);
}
static inline uint16_t Load16(const uint8_t* p) {
    return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}
static inline void Store16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8); p[1] = uint8_t(v);
}
static inline float LoadF32(const uint8_t* p) {
    uint32_t bits = Load32(p);
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

static inline InputEvent LoadInputEvent(const uint8_t* p) {
    InputEvent ev;
    ev.action = p[0];
    ev.pointerId = p[1];
    ev.x = LoadF32(p + 2);
    ev.y = LoadF32(p + 6);
    ev.pressure = LoadF32(p + 10);
    return ev;
}

size_t EncodeMirrorRequest(const MirrorRequest& in, uint8_t out[MIRROR_REQUEST_SIZE]) {
    out[0] = uint8_t((in.revision >> 24) & 0xFF);
    out[1] = uint8_t((in.revision >> 16) & 0xFF);
    out[2] = uint8_t((in.revision >> 8) & 0xFF);
    out[3] = uint8_t(in.revision & 0xFF);
    out[4] = in.mode;
    out[5] = in.profile;
    out[6] = 0;
    out[7] = 0;
    return MIRROR_REQUEST_SIZE;
}

bool DecodeMirrorRequest(const uint8_t* payload, size_t len, MirrorRequest& out) {
    if (!payload || len == 0) return false;
    if (len < MIRROR_REQUEST_SIZE) {
        // Version 1: a single byte, 1 meaning start and 0 meaning stop. There
        // was no profile and no revision, so the caller gets the defaults.
        out.revision = 0;
        out.mode = payload[0] ? MIRROR_MODE_REVERSE_SCREEN : MIRROR_MODE_FORWARD;
        out.profile = MIRROR_PROFILE_SMOOTH;
        return true;
    }
    out.revision = (uint32_t(payload[0]) << 24) | (uint32_t(payload[1]) << 16)
                 | (uint32_t(payload[2]) << 8)  |  uint32_t(payload[3]);
    out.mode = payload[4] <= MIRROR_MODE_REVERSE_BACK_CAMERA ? payload[4] : MIRROR_MODE_FORWARD;
    out.profile = payload[5] <= MIRROR_PROFILE_MAX ? payload[5] : MIRROR_PROFILE_SMOOTH;
    return true;
}

size_t EncodeMirrorStatus(const MirrorStatus& in, uint8_t out[MIRROR_STATUS_SIZE]) {
    out[0] = uint8_t((in.revision >> 24) & 0xFF);
    out[1] = uint8_t((in.revision >> 16) & 0xFF);
    out[2] = uint8_t((in.revision >> 8) & 0xFF);
    out[3] = uint8_t(in.revision & 0xFF);
    out[4] = in.mode;
    out[5] = in.profile;
    out[6] = uint8_t((in.width >> 8) & 0xFF);
    out[7] = uint8_t(in.width & 0xFF);
    out[8] = uint8_t((in.height >> 8) & 0xFF);
    out[9] = uint8_t(in.height & 0xFF);
    out[10] = in.fps;
    out[11] = uint8_t(in.quarterTurns & 0x03);
    out[12] = in.result;
    out[13] = in.reason;
    out[14] = in.unsolicited ? 0x01 : 0x00;
    out[15] = 0;
    return MIRROR_STATUS_SIZE;
}

bool DecodeMirrorStatus(const uint8_t* payload, size_t len, MirrorStatus& out) {
    if (!payload || len == 0) return false;
    if (len < MIRROR_STATUS_SIZE) {
        // Version 1: one byte, 1 meaning capturing. It says nothing about what
        // is being captured, so the honest reading is "the screen, details
        // unknown" rather than inventing a geometry.
        out.revision = 0;
        out.mode = payload[0] ? MIRROR_MODE_REVERSE_SCREEN : MIRROR_MODE_FORWARD;
        out.result = MIRROR_RESULT_APPLIED;
        return true;
    }
    out.revision = (uint32_t(payload[0]) << 24) | (uint32_t(payload[1]) << 16)
                 | (uint32_t(payload[2]) << 8)  |  uint32_t(payload[3]);
    out.mode = payload[4] <= MIRROR_MODE_REVERSE_BACK_CAMERA ? payload[4] : MIRROR_MODE_FORWARD;
    out.profile = payload[5] <= MIRROR_PROFILE_MAX ? payload[5] : MIRROR_PROFILE_SMOOTH;
    out.width  = uint16_t((uint16_t(payload[6]) << 8) | payload[7]);
    out.height = uint16_t((uint16_t(payload[8]) << 8) | payload[9]);
    out.fps = payload[10];
    // A byte outside 0-3 would rotate the picture into nonsense, so it is
    // clamped rather than trusted.
    out.quarterTurns = payload[11] & 0x03;
    out.result = payload[12] <= MIRROR_RESULT_IN_PROGRESS ? payload[12] : MIRROR_RESULT_APPLIED;
    out.reason = payload[13];
    out.unsolicited = (payload[14] & 0x01) != 0;
    return true;
}

bool SendAll(SOCKET s, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, reinterpret_cast<const char*>(data) + sent, int(len - sent), 0);
        if (n == SOCKET_ERROR || n == 0) return false;
        sent += size_t(n);
    }
    return true;
}

bool RecvExact(SOCKET s, uint8_t* data, size_t len) {
    size_t got = 0;
    while (got < len) {
        int n = recv(s, reinterpret_cast<char*>(data) + got, int(len - got), 0);
        if (n <= 0) return false;
        got += size_t(n);
    }
    return true;
}

bool RecvFrame(SOCKET s, FrameHeader& header, std::vector<uint8_t>& payload) {
    uint8_t hdr[10];
    if (!RecvExact(s, hdr, sizeof(hdr))) return false;

    const uint32_t frameLen = Load32(hdr);
    header.type = hdr[4];
    header.flags = hdr[5];
    header.seq = Load32(hdr + 6);

    if (frameLen < FRAME_HEADER_TAIL) return false;
    header.payloadLen = frameLen - FRAME_HEADER_TAIL;

    const uint32_t maxLen = (header.type == MSG_VIDEO_FRAME || header.type == MSG_REV_VIDEO_FRAME)
        ? MAX_VIDEO_PAYLOAD : MAX_CTRL_PAYLOAD;
    if (header.payloadLen > maxLen) return false;

    payload.resize(header.payloadLen);
    if (header.payloadLen > 0 && !RecvExact(s, payload.data(), header.payloadLen)) return false;
    return true;
}

ProtocolSession::ProtocolSession(SOCKET socket, TransportKind kind)
    : m_Socket(socket), m_Kind(kind) {
    BOOL noDelay = TRUE;
    setsockopt(m_Socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
}

ProtocolSession::~ProtocolSession() {
    if (m_Socket != INVALID_SOCKET) {
        closesocket(m_Socket);
        m_Socket = INVALID_SOCKET;
    }
}

bool ProtocolSession::ReadServerHello(const PairingToken& pairingToken) {
    DWORD timeoutMs = 5000;
    setsockopt(m_Socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    FrameHeader header;
    std::vector<uint8_t> payload;
    if (!RecvFrame(m_Socket, header, payload)) return false;
    if (header.type != MSG_HELLO || payload.size() < 5 || Load32(payload.data()) != PROTO_MAGIC) {
        SendReject(REJECT_PROTOCOL_ERROR);
        return false;
    }

    const uint8_t clientMajor = payload[4];
    if (clientMajor != PROTO_VER_MAJOR) {
        SendReject(REJECT_VERSION_MISMATCH);
        return false;
    }
    if (payload.size() != HELLO_PAYLOAD_SIZE) {
        SendReject(REJECT_PROTOCOL_ERROR);
        return false;
    }
    if (payload[6] != uint8_t(SessionRole::Forward) &&
        payload[6] != uint8_t(SessionRole::Reverse)) {
        SendReject(REJECT_BAD_ROLE);
        return false;
    }
    if (payload[7] != CODEC_AVC) {
        SendReject(REJECT_PROTOCOL_ERROR);
        return false;
    }

    std::copy_n(payload.data() + 16, m_DeviceId.size(), m_DeviceId.begin());
    const bool zeroId = std::all_of(m_DeviceId.begin(), m_DeviceId.end(), [](uint8_t b) { return b == 0; });
    m_SessionEpoch = Load64(payload.data() + 32);
    if (zeroId || m_SessionEpoch == 0) {
        SendReject(REJECT_PROTOCOL_ERROR);
        return false;
    }
    if (m_Kind == TransportKind::Wifi &&
        !std::equal(pairingToken.begin(), pairingToken.end(), payload.data() + 40)) {
        SendReject(REJECT_BAD_TOKEN);
        return false;
    }

    m_Role = static_cast<SessionRole>(payload[6]);
    return true;
}

bool ProtocolSession::SendServerHelloAck(uint16_t width, uint16_t height, uint8_t fps,
                                         const PairingToken& pairingToken) {

    uint8_t ack[HELLO_ACK_PAYLOAD_SIZE];
    ack[0] = PROTO_VER_MAJOR;
    ack[1] = PROTO_VER_MINOR;
    ack[2] = g_ServerCodec;
    ack[3] = fps;
    Store16(ack + 4, width);
    Store16(ack + 6, height);
    Store16(ack + 8, HEARTBEAT_INTERVAL_MS);
    Store16(ack + 10, HEARTBEAT_DEAD_MS);
    std::fill(ack + 12, ack + HELLO_ACK_PAYLOAD_SIZE, 0);
    if (m_Kind == TransportKind::Usb) {
        std::copy(pairingToken.begin(), pairingToken.end(), ack + 12);
    }

    std::lock_guard<std::mutex> lock(m_SendMutex);
    if (!SendFrameLocked(MSG_HELLO_ACK, 0, ack, sizeof(ack))) return false;

    DWORD timeoutMs = 0; // reader relies on heartbeat monitor, not socket timeouts
    setsockopt(m_Socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    m_LastRxTick = GetTickCount64();
    return true;
}

void ProtocolSession::Start(InputCallback onInput, DisplayCallback onDisplay,
                             ReverseVideoCallback onReverseVideo,
                             ReverseControlCallback onReverseControl,
                             MirrorStatusCallback onMirrorStatus,
                             ClosedCallback onClosed) {
    bool alreadyClosed = false;
    {
        std::lock_guard<std::mutex> lock(m_CloseMutex);
        if (m_Closed.load()) {
            alreadyClosed = true; // Close() ran before callbacks existed
        } else {
            m_OnInput = std::move(onInput);
            m_OnDisplay = std::move(onDisplay);
            m_OnReverseVideo = std::move(onReverseVideo);
            m_OnReverseControl = std::move(onReverseControl);
            m_OnMirrorStatus = std::move(onMirrorStatus);
            m_OnClosed = std::move(onClosed);
            m_Started = true;
        }
    }
    if (alreadyClosed) {
        // Deliver the closed notification Close() could not (exactly-once:
        // the callback was never installed, so Close() found it null).
        if (onClosed) onClosed(shared_from_this(), "closed before start");
        return;
    }
    m_LastRxTick = GetTickCount64();

    auto self = shared_from_this();
    std::thread([self]() { self->ReaderLoop(); }).detach();
    std::thread([self]() { self->MonitorLoop(); }).detach();
}

bool ProtocolSession::SendFrameLocked(uint8_t type, uint8_t flags, const uint8_t* payload, size_t len) {
    uint8_t hdr[10];
    Store32(hdr, uint32_t(len) + FRAME_HEADER_TAIL);
    hdr[4] = type;
    hdr[5] = flags;
    uint32_t seq = (type == MSG_VIDEO_FRAME) ? m_VideoSeq.fetch_add(1) : 0;
    Store32(hdr + 6, seq);

    if (!SendAll(m_Socket, hdr, sizeof(hdr))) return false;
    if (len > 0 && !SendAll(m_Socket, payload, len)) return false;
    return true;
}

bool ProtocolSession::SendReverseControl(uint8_t cmd, const std::string& detail) {
    if (m_Closed.load() || m_Role != SessionRole::Reverse) return false;
    std::vector<uint8_t> payload;
    payload.reserve(1 + detail.size());
    payload.push_back(cmd);
    payload.insert(payload.end(), detail.begin(), detail.end());
    std::lock_guard<std::mutex> lock(m_SendMutex);
    return SendFrameLocked(MSG_REV_CONTROL, 0, payload.data(), payload.size());
}

bool ProtocolSession::SendMirrorRequest(const MirrorRequest& request) {
    if (m_Closed.load() || m_Role != SessionRole::Forward) return false;
    uint8_t payload[MIRROR_REQUEST_SIZE];
    EncodeMirrorRequest(request, payload);
    std::lock_guard<std::mutex> lock(m_SendMutex);
    return SendFrameLocked(MSG_MIRROR_REQUEST, 0, payload, sizeof(payload));
}

bool ProtocolSession::SendVideo(const uint8_t* data, size_t len, uint8_t flags) {
    if (m_Closed.load() || m_Role != SessionRole::Forward || len > MAX_VIDEO_PAYLOAD) return false;
    std::lock_guard<std::mutex> lock(m_SendMutex);
    if (!SendFrameLocked(MSG_VIDEO_FRAME, flags, data, len)) {
        Close("video send failed");
        return false;
    }
    return true;
}

void ProtocolSession::SendReject(uint8_t reason) {
    std::lock_guard<std::mutex> lock(m_SendMutex);
    SendFrameLocked(MSG_REJECT, 0, &reason, 1);
    shutdown(m_Socket, SD_SEND); // flush a FIN so the reject reliably reaches the peer
}

void ProtocolSession::Close(const std::string& reason) {
    bool expected = false;
    if (!m_Closed.compare_exchange_strong(expected, true)) return;

    shutdown(m_Socket, SD_BOTH); // unblocks the reader thread

    // Take the callback under the lock, call it outside: exactly-once versus
    // the late-Start path, and no callback runs while we hold m_CloseMutex.
    ClosedCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_CloseMutex);
        cb = std::move(m_OnClosed);
        m_OnClosed = nullptr;
    }
    if (cb) cb(shared_from_this(), reason);
}

void ProtocolSession::ReaderLoop() {
    FrameHeader header;
    std::vector<uint8_t> payload;
    std::string closeReason = "peer disconnected";
    uint64_t inputMessages = 0;
    uint64_t inputSamples = 0;
    uint16_t maxInputBatch = 0;

    ULONGLONG inputWindowStart = GetTickCount64();
    ULONGLONG lastInputTick = 0;
    ULONGLONG maxInputGap = 0;   // the stall we are hunting: a burst means a gap before it
    auto recordInputMessage = [&](uint16_t samples) {
        const ULONGLONG nowTick = GetTickCount64();
        if (lastInputTick && nowTick - lastInputTick > maxInputGap) maxInputGap = nowTick - lastInputTick;
        lastInputTick = nowTick;
        ++inputMessages;
        inputSamples += samples;
        if (samples > maxInputBatch) maxInputBatch = samples;
        if (inputMessages >= 120) {
            // Samples per second is what actually decides stroke smoothness -
            // a 60Hz pen feels chunky, 120Hz+ feels like a pen.
            const ULONGLONG elapsed = GetTickCount64() - inputWindowStart;
            std::cout << "[input-rate] " << (elapsed ? inputSamples * 1000.0 / elapsed : 0.0)
                      << " samples/s, worst gap " << maxInputGap << "ms" << std::endl;
            maxInputGap = 0;
            inputWindowStart = GetTickCount64();
            std::cout << "[input-wire] messages=" << inputMessages
                      << " samples=" << inputSamples
                      << " avg=" << (double(inputSamples) / inputMessages)
                      << " max-batch=" << maxInputBatch << std::endl;
            inputMessages = 0;
            inputSamples = 0;
            maxInputBatch = 0;
        }
    };

    while (!m_Closed.load()) {
        if (!RecvFrame(m_Socket, header, payload)) break;
        m_LastRxTick = GetTickCount64();

        switch (header.type) {
        case MSG_SELECT_DISPLAY:
            if (m_Role != SessionRole::Forward) {
                closeReason = "display selection on reverse session";
                goto done;
            }
            if (payload.size() != 1 || payload[0] > 2) {
                closeReason = "malformed display selection";
                goto done;
            }
            if (m_OnDisplay) m_OnDisplay(payload[0]);
            break;
        case MSG_INPUT_EVENT: {
            if (m_Role != SessionRole::Forward) {
                closeReason = "input on reverse session";
                goto done;
            }
            if (payload.size() != INPUT_PAYLOAD_SIZE) {
                closeReason = "malformed input event";
                goto done;
            }
            InputEvent ev = LoadInputEvent(payload.data());
            if (m_OnInput) m_OnInput(ev);
            recordInputMessage(1);
            break;
        }
        case MSG_INPUT_BATCH: {
            if (m_Role != SessionRole::Forward) {
                closeReason = "input batch on reverse session";
                goto done;
            }
            if (payload.size() < INPUT_BATCH_HEADER_SIZE) {
                closeReason = "malformed input batch";
                goto done;
            }
            const uint16_t count = Load16(payload.data());
            const size_t expected = INPUT_BATCH_HEADER_SIZE + size_t(count) * INPUT_PAYLOAD_SIZE;
            if (count == 0 || payload.size() != expected) {
                closeReason = "malformed input batch";
                goto done;
            }
            const uint8_t* sample = payload.data() + INPUT_BATCH_HEADER_SIZE;
            for (uint16_t i = 0; i < count; ++i, sample += INPUT_PAYLOAD_SIZE) {
                if (m_OnInput) m_OnInput(LoadInputEvent(sample));
            }
            recordInputMessage(count);
            break;
        }
        case MSG_PING: {
            std::lock_guard<std::mutex> lock(m_SendMutex);
            if (!SendFrameLocked(MSG_PONG, 0, payload.data(), payload.size())) {
                closeReason = "pong send failed";
                goto done;
            }
            break;
        }
        case MSG_PONG:
            break;
        case MSG_REV_VIDEO_FRAME:
            if (m_Role != SessionRole::Reverse) {
                closeReason = "reverse video on forward session";
                goto done;
            }
            if (m_OnReverseVideo) {
                m_OnReverseVideo(header.flags, header.seq, payload.data(), payload.size());
            }
            break;
        case MSG_REV_CONTROL:
            if (m_Role != SessionRole::Reverse) {
                closeReason = "reverse control on forward session";
                goto done;
            }
            if (payload.empty()) {
                closeReason = "malformed reverse control";
                goto done;
            }
            if (m_OnReverseControl) {
                m_OnReverseControl(payload[0], std::string(payload.begin() + 1, payload.end()));
            }
            break;
        case MSG_MIRROR_REQUEST:
            // The server SENDS this; a client must never send it. A client->server
            // request arriving here is a protocol error.
            closeReason = "mirror request received on server";
            goto done;
        case MSG_MIRROR_STATUS:
            if (m_Role != SessionRole::Forward) {
                closeReason = "mirror status on reverse session";
                goto done;
            }
            {
                // DecodeMirrorStatus carries its own version-1 fallback, so the
                // one-byte-from-an-older-tablet case is handled there rather
                // than duplicated here.
                MirrorStatus st;
                if (!DecodeMirrorStatus(payload.data(), payload.size(), st)) {
                    closeReason = "malformed mirror status";
                    goto done;
                }
                if (m_OnMirrorStatus) m_OnMirrorStatus(st);
            }
            break;
        case MSG_DISCONNECT:
            closeReason = "client requested disconnect";
            goto done;
        default:
            closeReason = "unknown message type";
            goto done;
        }
    }
done:
    Close(closeReason);
}

void ProtocolSession::MonitorLoop() {
    while (!m_Closed.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const uint64_t last = m_LastRxTick.load();
        if (last != 0 && GetTickCount64() - last > HEARTBEAT_DEAD_MS) {
            Close("heartbeat timeout");
            return;
        }
    }
}

} // namespace superclone
