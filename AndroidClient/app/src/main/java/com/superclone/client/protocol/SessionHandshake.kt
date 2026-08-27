package com.superclone.client.protocol

import android.util.Log
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.Socket

internal data class HandshakeResult(
    val codec: Int,
    val fps: Int,
    val width: Int,
    val height: Int,
    val heartbeatMs: Long,
    val deadMs: Long,
)

internal fun performClientHandshake(
    socket: Socket,
    input: DataInputStream,
    output: DataOutputStream,
    identity: PairingIdentity,
    isUsb: Boolean,
    role: Int,
    width: Int,
    height: Int,
    fps: Int,
): HandshakeResult? {
    socket.soTimeout = 5000
    val hello = ByteArray(Protocol.HELLO_SIZE)
    writeInt(hello, 0, Protocol.MAGIC)
    hello[4] = Protocol.VER_MAJOR.toByte()
    hello[5] = Protocol.VER_MINOR.toByte()
    hello[6] = role.toByte()
    hello[7] = Protocol.CODEC_AVC.toByte()
    writeShort(hello, 8, width)
    writeShort(hello, 10, height)
    hello[12] = fps.toByte()
    identity.deviceId.copyInto(hello, destinationOffset = 16)
    writeLong(hello, 32, identity.newSessionEpoch())
    identity.pairingToken().copyInto(hello, destinationOffset = 40)

    output.writeInt(hello.size + Protocol.FRAME_HEADER_TAIL)
    output.writeByte(Protocol.MSG_HELLO)
    output.writeByte(0)
    output.writeInt(0)
    output.write(hello)
    output.flush()

    val frameLen = input.readInt()
    if (frameLen < Protocol.FRAME_HEADER_TAIL) return null
    val type = input.readUnsignedByte()
    input.readUnsignedByte()
    input.readInt()
    val payloadLen = frameLen - Protocol.FRAME_HEADER_TAIL
    if (payloadLen > Protocol.MAX_CTRL_PAYLOAD) return null
    val payload = ByteArray(payloadLen)
    input.readFully(payload)
    if (type == Protocol.MSG_REJECT) {
        val reason = payload.firstOrNull()?.toInt()?.and(0xFF) ?: -1
        Log.w("SuperClone_Handshake", "Server rejected $role session: ${rejectReason(reason)}")
        return null
    }
    if (type != Protocol.MSG_HELLO_ACK || payload.size != Protocol.HELLO_ACK_SIZE ||
        (payload[0].toInt() and 0xFF) != Protocol.VER_MAJOR) return null

    val streamWidth = readShort(payload, 4)
    val streamHeight = readShort(payload, 6)
    if (!Protocol.isValidVideoSize(streamWidth, streamHeight)) return null
    val returnedToken = payload.copyOfRange(12, 12 + Protocol.PAIRING_TOKEN_SIZE)
    if (isUsb) {
        if (returnedToken.all { it.toInt() == 0 }) return null
        identity.storePairingToken(returnedToken)
    } else if (returnedToken.any { it.toInt() != 0 }) {
        return null // secrets are provisioned only through physical USB trust
    }

    socket.soTimeout = 0
    return HandshakeResult(
        codec = payload[2].toInt() and 0xFF,
        fps = payload[3].toInt() and 0xFF,
        width = streamWidth,
        height = streamHeight,
        heartbeatMs = readShort(payload, 8).toLong(),
        deadMs = readShort(payload, 10).toLong(),
    )
}

private fun rejectReason(reason: Int): String = when (reason) {
    Protocol.REJECT_VERSION_MISMATCH -> "version mismatch"
    Protocol.REJECT_BUSY -> "busy"
    Protocol.REJECT_BAD_TOKEN -> "pairing token required"
    Protocol.REJECT_SECOND_DEVICE -> "another tablet is active"
    Protocol.REJECT_BAD_ROLE -> "invalid role"
    Protocol.REJECT_PROTOCOL_ERROR -> "protocol error"
    else -> "reason $reason"
}

internal fun writeInt(buf: ByteArray, at: Int, value: Int) {
    buf[at] = (value ushr 24).toByte(); buf[at + 1] = (value ushr 16).toByte()
    buf[at + 2] = (value ushr 8).toByte(); buf[at + 3] = value.toByte()
}

internal fun writeShort(buf: ByteArray, at: Int, value: Int) {
    buf[at] = (value ushr 8).toByte(); buf[at + 1] = value.toByte()
}

internal fun readShort(buf: ByteArray, at: Int): Int =
    ((buf[at].toInt() and 0xFF) shl 8) or (buf[at + 1].toInt() and 0xFF)

private fun writeLong(buf: ByteArray, at: Int, value: Long) {
    for (i in 0..7) buf[at + i] = (value ushr ((7 - i) * 8)).toByte()
}
