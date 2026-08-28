#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cstdint>
#include <array>
#include <vector>
#include <functional>
#include <thread>
#include <mutex>
#include <atomic>
#include <memory>
#include <string>

namespace superclone {

// Wire format (all fields big-endian):
//   uint32 frameLen   (= 6 + payload size)
//   uint8  type
//   uint8  flags
//   uint32 seq
//   bytes  payload[frameLen - 6]
enum MsgType : uint8_t {
    MSG_HELLO       = 0x01,
    MSG_HELLO_ACK   = 0x02,
    MSG_REJECT      = 0x03,
    MSG_VIDEO_FRAME = 0x10,
    MSG_REV_VIDEO_FRAME = 0x11,
    MSG_SELECT_DISPLAY = 0x12,
    MSG_REV_CONTROL = 0x13,
    MSG_MIRROR_REQUEST = 0x14, // PC -> tablet: see MirrorRequest below
    MSG_MIRROR_STATUS  = 0x15, // tablet -> PC: see MirrorStatus below
    MSG_INPUT_EVENT = 0x20,
    MSG_INPUT_BATCH = 0x21,
    MSG_PING        = 0x30,
    MSG_PONG        = 0x31,
    MSG_DISCONNECT  = 0x3F,
};

// 1 = AVC (H.264), 2 = HEVC (H.265). The server picks and tells the client in
// HELLO_ACK; the client configures its decoder from that byte.
constexpr uint8_t CODEC_AVC  = 1;
constexpr uint8_t CODEC_HEVC = 2;
extern uint8_t g_ServerCodec;

constexpr uint8_t FLAG_VIDEO_CONFIG    = 0x01; // payload starts with SPS/PPS and contains an IDR
constexpr uint8_t FLAG_VIDEO_KEYFRAME  = 0x02; // payload starts with an IDR
constexpr uint8_t FLAG_VIDEO_SYNTHETIC = 0x80; // transport-test payload, client must not decode

// ---- Mirror request/status ------------------------------------------------
//
// Both messages carry the WHOLE state rather than a delta. Re-sending an
// unchanged state is a no-op, so a lost or duplicated message costs nothing
// and there is no ordering problem to reason about.
constexpr uint8_t MIRROR_MODE_FORWARD              = 0;
constexpr uint8_t MIRROR_MODE_REVERSE_SCREEN       = 1;
constexpr uint8_t MIRROR_MODE_REVERSE_FRONT_CAMERA = 2;
constexpr uint8_t MIRROR_MODE_REVERSE_BACK_CAMERA  = 3;

constexpr uint8_t MIRROR_PROFILE_SMOOTH = 0;  // 1280x800 @ 60 - the only true 60
constexpr uint8_t MIRROR_PROFILE_SHARP  = 1;  // 1920x1080 @ 30 - steady, readable
constexpr uint8_t MIRROR_PROFILE_MAX    = 2;  // 1920x1080 uncapped - measured

constexpr uint8_t MIRROR_RESULT_APPLIED     = 0;
constexpr uint8_t MIRROR_RESULT_ROLLED_BACK = 1;
constexpr uint8_t MIRROR_RESULT_STOPPED     = 2;
constexpr uint8_t MIRROR_RESULT_IN_PROGRESS = 3;

constexpr uint8_t MIRROR_REASON_NONE                = 0;
constexpr uint8_t MIRROR_REASON_CAMERA_PERMISSION   = 1;
constexpr uint8_t MIRROR_REASON_CAMERA_UNAVAILABLE  = 2;
constexpr uint8_t MIRROR_REASON_PROFILE_UNSUPPORTED = 3;
constexpr uint8_t MIRROR_REASON_ENCODER_FAILED      = 4;
constexpr uint8_t MIRROR_REASON_CONSENT_DENIED      = 5;
constexpr uint8_t MIRROR_REASON_ACTIVITY_UNAVAILABLE = 6;
constexpr uint8_t MIRROR_REASON_TABLET_TIMEOUT      = 7;
constexpr uint8_t MIRROR_REASON_THERMAL             = 8;

constexpr uint8_t MIRROR_PROTOCOL_VERSION = 2;
constexpr size_t  MIRROR_REQUEST_SIZE = 8;
constexpr size_t  MIRROR_STATUS_SIZE  = 16;

struct MirrorRequest {
    uint32_t revision = 0;
    uint8_t  mode = MIRROR_MODE_FORWARD;
    uint8_t  profile = MIRROR_PROFILE_SMOOTH;
};

struct MirrorStatus {
    uint32_t revision = 0;
    uint8_t  mode = MIRROR_MODE_FORWARD;
    uint8_t  profile = MIRROR_PROFILE_SMOOTH;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t  fps = 0;
    uint8_t  quarterTurns = 0;
    uint8_t  result = MIRROR_RESULT_APPLIED;
    uint8_t  reason = MIRROR_REASON_NONE;
    bool     unsolicited = false;
};

size_t EncodeMirrorRequest(const MirrorRequest& in, uint8_t out[MIRROR_REQUEST_SIZE]);
bool   DecodeMirrorRequest(const uint8_t* payload, size_t len, MirrorRequest& out);
size_t EncodeMirrorStatus(const MirrorStatus& in, uint8_t out[MIRROR_STATUS_SIZE]);
bool   DecodeMirrorStatus(const uint8_t* payload, size_t len, MirrorStatus& out);

constexpr uint8_t REV_STOP_PROJECTION_REVOKED = 1;
constexpr uint8_t REV_STOP_USER               = 2;
constexpr uint8_t REV_STOP_ACTIVITY           = 3;
constexpr uint8_t REV_STOP_CAPTURE_ERROR      = 4;

// REJECT reasons
constexpr uint8_t REJECT_VERSION_MISMATCH = 1;
constexpr uint8_t REJECT_BUSY             = 2;
constexpr uint8_t REJECT_BAD_TOKEN        = 3;
constexpr uint8_t REJECT_SECOND_DEVICE    = 4;
constexpr uint8_t REJECT_BAD_ROLE         = 5;
constexpr uint8_t REJECT_PROTOCOL_ERROR   = 6;

constexpr uint32_t FRAME_HEADER_TAIL = 6; // type + flags + seq, counted inside frameLen
constexpr uint32_t MAX_VIDEO_PAYLOAD = 8 * 1024 * 1024;
constexpr uint32_t MAX_CTRL_PAYLOAD  = 64 * 1024;
constexpr uint32_t PROTO_MAGIC       = 0x53434C4E; // "SCLN"
constexpr uint8_t  PROTO_VER_MAJOR   = 2;
constexpr uint8_t  PROTO_VER_MINOR   = 0;
constexpr uint16_t HEARTBEAT_INTERVAL_MS = 1000;
constexpr uint16_t HEARTBEAT_DEAD_MS     = 3000;

constexpr size_t DEVICE_ID_SIZE          = 16;
constexpr size_t PAIRING_TOKEN_SIZE      = 16;
constexpr size_t HELLO_PAYLOAD_SIZE      = 56;
constexpr size_t HELLO_ACK_PAYLOAD_SIZE  = 28;
constexpr size_t INPUT_PAYLOAD_SIZE     = 14;
constexpr size_t INPUT_BATCH_HEADER_SIZE = 2;

enum class TransportKind { Usb, Wifi };
enum class SessionRole : uint8_t { Forward = 1, Reverse = 2 };
using DeviceId = std::array<uint8_t, DEVICE_ID_SIZE>;
using PairingToken = std::array<uint8_t, PAIRING_TOKEN_SIZE>;

struct FrameHeader {
    uint8_t  type = 0;
    uint8_t  flags = 0;
    uint32_t seq = 0;
    uint32_t payloadLen = 0;
};

// Pen actions beyond MotionEvent.actionMasked. 4/5 carry hover state so the
// brush cursor tracks the pen before it touches the glass, the way a real pen
// display behaves.
constexpr uint8_t ACTION_HOVER = 4;        // in range, not in contact
constexpr uint8_t ACTION_HOVER_EXIT = 5;   // pen left proximity

// Pen modifier bits packed into the HIGH nibble of the pointerId byte (a real
// pointer id never exceeds 9), so the 14-byte input payload is unchanged.
constexpr uint8_t PENBIT_BARREL  = 0x10;   // side button held
constexpr uint8_t PENBIT_ERASER  = 0x20;   // eraser end / inverted

struct InputEvent {
    uint8_t action;    // MotionEvent.actionMasked (0=down 1=up 2=move 3=cancel) or ACTION_HOVER*
    uint8_t pointerId; // low nibble = pointer id, high nibble = PENBIT_*
    float   x;         // normalized 0..1 relative to the client surface
    float   y;
    float   pressure;
};

bool SendAll(SOCKET s, const uint8_t* data, size_t len);
bool RecvExact(SOCKET s, uint8_t* data, size_t len);
bool RecvFrame(SOCKET s, FrameHeader& header, std::vector<uint8_t>& payload);

// One handshaken streaming session over a connected socket. Reader/monitor
// threads are detached and keep the object alive through shared_ptr, so the
// owner may drop its reference at any time; Close() is idempotent.
class ProtocolSession : public std::enable_shared_from_this<ProtocolSession> {
public:
    using InputCallback  = std::function<void(const InputEvent&)>;
    using DisplayCallback = std::function<void(uint8_t target)>;
    using ReverseVideoCallback = std::function<void(uint8_t flags, uint32_t seq,
                                                     const uint8_t* data, size_t len)>;
    using ReverseControlCallback = std::function<void(uint8_t reason, const std::string& detail)>;
    // What the tablet says it is actually delivering (the namespace-scope
    // MirrorStatus above). Reporting the request back to the user instead of
    // this is how the dashboard came to claim a resolution the tablet had
    // never encoded.
    using MirrorStatusCallback = std::function<void(const MirrorStatus&)>;
    using ClosedCallback = std::function<void(std::shared_ptr<ProtocolSession>, const std::string& reason)>;

    ProtocolSession(SOCKET socket, TransportKind kind);
    ~ProtocolSession();

    // Server side handshake is split so registry admission can reject a second
    // DeviceId before any HELLO_ACK is sent.
    bool ReadServerHello(const PairingToken& pairingToken);
    bool SendServerHelloAck(uint16_t width, uint16_t height, uint8_t fps,
                            const PairingToken& pairingToken);

    void Start(InputCallback onInput, DisplayCallback onDisplay,
                ReverseVideoCallback onReverseVideo, ReverseControlCallback onReverseControl,
                MirrorStatusCallback onMirrorStatus, ClosedCallback onClosed);
    bool SendVideo(const uint8_t* data, size_t len, uint8_t flags);
    bool SendReverseControl(uint8_t cmd, const std::string& detail);
    // Sends the request encoded exactly as EncodeMirrorRequest would - see
    // Protocol.h's Mirror request/status comment for why the whole state is
    // resent each time rather than a delta.
    bool SendMirrorRequest(const MirrorRequest& request);
    void SendReject(uint8_t reason);
    void Close(const std::string& reason);

    TransportKind Kind() const { return m_Kind; }
    SessionRole Role() const { return m_Role; }
    const DeviceId& Id() const { return m_DeviceId; }
    bool IsAlive() const { return !m_Closed.load(); }

private:
    void ReaderLoop();
    void MonitorLoop();
    bool SendFrameLocked(uint8_t type, uint8_t flags, const uint8_t* payload, size_t len);

    SOCKET m_Socket;
    TransportKind m_Kind;
    SessionRole m_Role = SessionRole::Forward;
    DeviceId m_DeviceId{};
    uint64_t m_SessionEpoch = 0;
    std::mutex m_SendMutex;
    std::atomic<bool> m_Closed{ false };
    std::atomic<bool> m_Started{ false };
    std::atomic<uint64_t> m_LastRxTick{ 0 };
    std::atomic<uint32_t> m_VideoSeq{ 0 };
    InputCallback m_OnInput;
    DisplayCallback m_OnDisplay;
    ReverseVideoCallback m_OnReverseVideo;
    ReverseControlCallback m_OnReverseControl;
    MirrorStatusCallback m_OnMirrorStatus;
    ClosedCallback m_OnClosed;
    std::mutex m_CloseMutex;
};

} // namespace superclone
