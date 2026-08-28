package com.superclone.client.protocol

/**
 * Wire format (all fields big-endian):
 *   uint32 frameLen   (= 6 + payload size)
 *   uint8  type
 *   uint8  flags
 *   uint32 seq
 *   bytes  payload[frameLen - 6]
 */
object Protocol {
    const val MAGIC = 0x53434C4E // "SCLN"
    const val VER_MAJOR = 2
    const val VER_MINOR = 0

    const val MSG_HELLO = 0x01
    const val MSG_HELLO_ACK = 0x02
    const val MSG_REJECT = 0x03
    const val MSG_VIDEO_FRAME = 0x10
    const val MSG_REV_VIDEO_FRAME = 0x11
    const val MSG_SELECT_DISPLAY = 0x12
    const val MSG_REV_CONTROL = 0x13
    const val MSG_MIRROR_REQUEST = 0x14 // PC -> tablet: action, source, profile
    const val MSG_MIRROR_STATUS = 0x15  // tablet -> PC: state + what is applied

    // Mirror request/status payloads. The single-byte request (1 start / 0 stop)
    // still parses, so an older PC keeps working; the longer form says what to
    // capture and how.
    //
    //   request: [0] action, [1] source, [2] profile
    //   status:  [0] state, [1] source, [2] profile,
    //            [3..4] width, [5..6] height, [7] fps   (all big-endian)
    //
    // Status reports what the tablet *applied*. The encoder falls back when a
    // profile is unsupported, and reporting the request instead of the result is
    // how the dashboard came to show a resolution that was never used.
    const val MIRROR_STOP = 0
    const val MIRROR_START = 1
    const val MIRROR_RECONFIGURE = 2

    const val MIRROR_SRC_SCREEN = 0
    const val MIRROR_SRC_CAMERA_FRONT = 1
    const val MIRROR_SRC_CAMERA_BACK = 2

    // This tablet exposes only software AVC encoders, so 1920x1080@60 is
    // rejected by the codec and the honest ceiling at full height is near 50.
    const val MIRROR_PROFILE_SMOOTH = 0 // 1280x800 @ 60 - the only true 60
    const val MIRROR_PROFILE_SHARP = 1  // 1920x1080 @ 30 - steady, readable
    const val MIRROR_PROFILE_MAX = 2    // 1920x1080 uncapped - measured, ~36-52
    const val MSG_INPUT_EVENT = 0x20
    const val MSG_INPUT_BATCH = 0x21
    const val MSG_PING = 0x30
    const val MSG_PONG = 0x31
    const val MSG_DISCONNECT = 0x3F

    const val FLAG_VIDEO_CONFIG = 0x01     // payload starts with SPS/PPS and contains an IDR
    const val FLAG_VIDEO_KEYFRAME = 0x02   // payload starts with an IDR
    const val FLAG_VIDEO_SYNTHETIC = 0x80  // transport-test payload, do not decode

    const val REV_STOP_PROJECTION_REVOKED = 1
    const val REV_STOP_USER = 2
    const val REV_STOP_ACTIVITY = 3
    const val REV_STOP_CAPTURE_ERROR = 4

    const val FRAME_HEADER_TAIL = 6
    const val MAX_VIDEO_PAYLOAD = 8 * 1024 * 1024
    const val MAX_CTRL_PAYLOAD = 64 * 1024

    const val DEVICE_ID_SIZE = 16
    const val PAIRING_TOKEN_SIZE = 16
    const val HELLO_SIZE = 56
    const val HELLO_ACK_SIZE = 28
    const val INPUT_SIZE = 14
    const val INPUT_BATCH_HEADER_SIZE = 2

    const val CODEC_AVC = 1
    const val CODEC_HEVC = 2
    const val ROLE_FORWARD = 1
    const val ROLE_REVERSE = 2

    const val REJECT_VERSION_MISMATCH = 1
    const val REJECT_BUSY = 2
    const val REJECT_BAD_TOKEN = 3
    const val REJECT_SECOND_DEVICE = 4
    const val REJECT_BAD_ROLE = 5
    const val REJECT_PROTOCOL_ERROR = 6

    private const val MIN_VIDEO_DIMENSION = 16
    private const val MAX_VIDEO_DIMENSION = 8192

    fun isValidVideoSize(width: Int, height: Int): Boolean =
        width in MIN_VIDEO_DIMENSION..MAX_VIDEO_DIMENSION &&
            height in MIN_VIDEO_DIMENSION..MAX_VIDEO_DIMENSION
}

/** One normalized pen/touch sample as represented on the wire. */
data class InputSample(
    val action: Int,
    val pointerId: Int,
    val x: Float,
    val y: Float,
    val pressure: Float,
)
