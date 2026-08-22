package com.superclone.client.protocol

import android.os.SystemClock
import android.util.Log
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.Socket
import java.util.concurrent.CountDownLatch
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * One handshaken streaming session (client side). Owns a reader thread, a single
 * serialized writer thread, a heartbeat pinger, and a liveness watchdog.
 */
class ProtocolSession(
    private val socket: Socket,
    private val onVideoFrame: (flags: Int, seq: Long, payload: ByteArray) -> Unit
) {
    private val tag = "SuperClone_Session"
    private val input = DataInputStream(BufferedInputStream(socket.getInputStream(), 64 * 1024))
    private val output = DataOutputStream(BufferedOutputStream(socket.getOutputStream(), 16 * 1024))
    private val closed = AtomicBoolean(false)
    private val closedLatch = CountDownLatch(1)
    private val writeQueue = LinkedBlockingQueue<ByteArray>(256)

    @Volatile var closeReason: String = "closed"; private set
    // Monotonic clock: Huawei's aggressive wall-clock sync would otherwise fake
    // heartbeat timeouts (or extend the dead-window) on a healthy link.
    @Volatile private var lastRxMs = SystemClock.elapsedRealtime()
    private var heartbeatMs = 1000L
    private var deadMs = 3000L

    var negotiatedWidth = 0; private set
    var negotiatedHeight = 0; private set
    var negotiatedFps = 0; private set

    init {
        socket.tcpNoDelay = true
    }

    /** Blocking HELLO/HELLO_ACK exchange with a 5s deadline. */
    fun handshake(width: Int, height: Int, fps: Int): Boolean {
        return try {
            socket.soTimeout = 5000

            val hello = ByteArray(Protocol.HELLO_SIZE)
            writeInt(hello, 0, Protocol.MAGIC)
            hello[4] = Protocol.VER_MAJOR.toByte()
            hello[5] = Protocol.VER_MINOR.toByte()
            hello[6] = Protocol.ROLE_CLIENT.toByte()
            hello[7] = Protocol.CODEC_AVC.toByte()
            writeShort(hello, 8, width)
            writeShort(hello, 10, height)
            hello[12] = fps.toByte()

            writeFrame(Protocol.MSG_HELLO, 0, 0, hello)
            output.flush()

            val frameLen = input.readInt()
            if (frameLen < Protocol.FRAME_HEADER_TAIL) return false
            val type = input.readUnsignedByte()
            input.readUnsignedByte() // flags
            input.readInt()          // seq
            val payloadLen = frameLen - Protocol.FRAME_HEADER_TAIL
            if (payloadLen > Protocol.MAX_CTRL_PAYLOAD) return false
            val payload = ByteArray(payloadLen)
            input.readFully(payload)

            if (type == Protocol.MSG_REJECT) {
                Log.w(tag, "Server rejected session, reason=${if (payload.isNotEmpty()) payload[0].toInt() else -1}")
                return false
            }
            if (type != Protocol.MSG_HELLO_ACK || payload.size != Protocol.HELLO_ACK_SIZE) return false

            negotiatedFps = payload[3].toInt() and 0xFF
            negotiatedWidth = readShort(payload, 4)
            negotiatedHeight = readShort(payload, 6)
            heartbeatMs = readShort(payload, 8).toLong()
            deadMs = readShort(payload, 10).toLong()

            socket.soTimeout = 0 // watchdog owns liveness from here on
            lastRxMs = SystemClock.elapsedRealtime()
            Log.d(tag, "Handshake OK: ${negotiatedWidth}x${negotiatedHeight}@${negotiatedFps}, hb=$heartbeatMs/$deadMs")
            true
        } catch (e: Exception) {
            Log.e(tag, "Handshake failed: ${e.message}")
            false
        }
    }

    fun start() {
        // Daemon: a leaked session must never keep the process alive.
        Thread({ readerLoop() }, "scln-reader").apply { isDaemon = true }.start()
        Thread({ writerLoop() }, "scln-writer").apply { isDaemon = true }.start()
        Thread({ pingerLoop() }, "scln-pinger").apply { isDaemon = true }.start()
        Thread({ watchdogLoop() }, "scln-watchdog").apply { isDaemon = true }.start()
    }

    /** Coordinates are normalized 0..1 relative to the client surface. */
    fun sendInput(action: Int, pointerId: Int, x: Float, y: Float, pressure: Float) {
        val payload = ByteArray(Protocol.INPUT_SIZE)
        payload[0] = action.toByte()
        payload[1] = pointerId.toByte()
        writeInt(payload, 2, x.toRawBits())
        writeInt(payload, 6, y.toRawBits())
        writeInt(payload, 10, pressure.toRawBits())
        val frame = buildFrame(Protocol.MSG_INPUT_EVENT, 0, 0, payload)

        // MOVE may be coalesced away under congestion. DOWN/UP/CANCEL get a
        // short bounded wait - never an unbounded put(), because this is called
        // from the UI thread and a full queue means the link is dying anyway
        // (the watchdog will reap it).
        if (action == 2 /* ACTION_MOVE */) {
            writeQueue.offer(frame)
        } else {
            try {
                if (!writeQueue.offer(frame, 50, TimeUnit.MILLISECONDS)) {
                    Log.w(tag, "Input queue full - dropped non-MOVE action $action")
                }
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
    }

    fun awaitClosed() {
        try {
            closedLatch.await()
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    fun close(reason: String) {
        if (!closed.compareAndSet(false, true)) return
        closeReason = reason
        try { socket.close() } catch (_: Exception) {}
        closedLatch.countDown()
        Log.d(tag, "Session closed: $reason")
    }

    val isAlive: Boolean get() = !closed.get()

    // ---- internals ----

    private fun readerLoop() {
        try {
            while (!closed.get()) {
                val frameLen = input.readInt()
                if (frameLen < Protocol.FRAME_HEADER_TAIL) { close("malformed frame length"); return }
                val type = input.readUnsignedByte()
                val flags = input.readUnsignedByte()
                val seq = input.readInt().toLong() and 0xFFFFFFFFL
                val payloadLen = frameLen - Protocol.FRAME_HEADER_TAIL
                val maxLen = if (type == Protocol.MSG_VIDEO_FRAME) Protocol.MAX_VIDEO_PAYLOAD else Protocol.MAX_CTRL_PAYLOAD
                if (payloadLen > maxLen) { close("oversized frame"); return }
                val payload = ByteArray(payloadLen)
                input.readFully(payload)
                lastRxMs = SystemClock.elapsedRealtime()

                when (type) {
                    Protocol.MSG_VIDEO_FRAME -> onVideoFrame(flags, seq, payload)
                    // put(), not offer(): dropping PONGs under congestion would get
                    // a slow-but-alive link reaped by the server's 3s dead-timer.
                    Protocol.MSG_PING -> writeQueue.put(buildFrame(Protocol.MSG_PONG, 0, 0, payload))
                    Protocol.MSG_PONG -> {}
                    Protocol.MSG_REJECT -> { close("rejected by server"); return }
                    Protocol.MSG_DISCONNECT -> { close("server disconnected"); return }
                    else -> { close("unknown message type $type"); return }
                }
            }
        } catch (e: Exception) {
            close("connection lost: ${e.message}")
        }
    }

    private fun writerLoop() {
        try {
            while (!closed.get()) {
                val frame = writeQueue.poll(250, TimeUnit.MILLISECONDS) ?: continue
                output.write(frame)
                output.flush()
            }
        } catch (e: Exception) {
            close("write failed: ${e.message}")
        }
    }

    private fun pingerLoop() {
        try {
            while (!closed.get()) {
                Thread.sleep(heartbeatMs)
                if (closed.get()) return
                val ts = ByteArray(8)
                val now = System.currentTimeMillis() // payload timestamp only; nothing consumes it
                for (i in 0..7) ts[i] = (now shr ((7 - i) * 8)).toByte()
                writeQueue.put(buildFrame(Protocol.MSG_PING, 0, 0, ts))
            }
        } catch (_: InterruptedException) {
        }
    }

    private fun watchdogLoop() {
        try {
            while (!closed.get()) {
                Thread.sleep(500)
                if (SystemClock.elapsedRealtime() - lastRxMs > deadMs) {
                    close("heartbeat timeout")
                    return
                }
            }
        } catch (_: InterruptedException) {
        }
    }

    private fun buildFrame(type: Int, flags: Int, seq: Int, payload: ByteArray): ByteArray {
        val frame = ByteArray(10 + payload.size)
        writeInt(frame, 0, payload.size + Protocol.FRAME_HEADER_TAIL)
        frame[4] = type.toByte()
        frame[5] = flags.toByte()
        writeInt(frame, 6, seq)
        payload.copyInto(frame, 10)
        return frame
    }

    private fun writeFrame(type: Int, flags: Int, seq: Int, payload: ByteArray) {
        output.write(buildFrame(type, flags, seq, payload))
    }

    private fun writeInt(buf: ByteArray, at: Int, v: Int) {
        buf[at] = (v ushr 24).toByte(); buf[at + 1] = (v ushr 16).toByte()
        buf[at + 2] = (v ushr 8).toByte(); buf[at + 3] = v.toByte()
    }

    private fun writeShort(buf: ByteArray, at: Int, v: Int) {
        buf[at] = (v ushr 8).toByte(); buf[at + 1] = v.toByte()
    }

    private fun readShort(buf: ByteArray, at: Int): Int =
        ((buf[at].toInt() and 0xFF) shl 8) or (buf[at + 1].toInt() and 0xFF)
}
