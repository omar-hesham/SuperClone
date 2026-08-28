package com.superclone.client.protocol

import android.os.SystemClock
import android.util.Log
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.Socket
import java.util.ArrayDeque
import java.util.concurrent.CountDownLatch
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

/**
 * One handshaken streaming session (client side). The socket reader only parses
 * frames; an SPSC handoff feeds a dedicated ordered decoder worker so codec
 * waits can never stop the ADB/TCP stream from draining.
 */
class ProtocolSession(
    private val socket: Socket,
    private val identity: PairingIdentity,
    private val isUsb: Boolean,
    private val onVideoFrame: (flags: Int, seq: Long, payload: ByteArray) -> Unit,
    private val onMirrorRequest: ((action: Int, source: Int, profile: Int) -> Unit)? = null
) {
    private val tag = "SuperClone_Session"
    private val input = DataInputStream(BufferedInputStream(socket.getInputStream(), 64 * 1024))
    private val output = DataOutputStream(BufferedOutputStream(socket.getOutputStream(), 16 * 1024))
    private val closed = AtomicBoolean(false)
    private val closedLatch = CountDownLatch(1)
    private val decoderStoppedLatch = CountDownLatch(1)

    private data class OutboundFrame(val bytes: ByteArray, val droppable: Boolean)
    private val writeQueue = LinkedBlockingQueue<OutboundFrame>(256)
    private val writeEnqueueLock = Any()

    private data class VideoAccessUnit(val flags: Int, val seq: Long, val payload: ByteArray)
    // Single SPSC handoff slot. The reader appends to the pending batch and the
    // decoder atomically swaps the whole batch out. The slot is unbounded by
    // design: compressed H.264 reference AUs must remain ordered and undropped.
    private val videoHandoff = Object()
    private var pendingVideoBatch = ArrayDeque<VideoAccessUnit>()
    private val pendingVideoCount = AtomicInteger(0)
    private var videoQueueHighWater = 0

    private var rxStatStartedMs = SystemClock.elapsedRealtime()
    private var rxStatFrames = 0
    private var rxStatBytes = 0L
    private var decodeStatFrames = 0
    private var decodeStatCallbackNs = 0L

    private var inputStatMessages = 0
    private var inputStatSamples = 0L
    private var inputStatMaxBatch = 0

    @Volatile var closeReason: String = "closed"; private set
    // Monotonic clock: Huawei's aggressive wall-clock sync would otherwise fake
    // heartbeat timeouts (or extend the dead-window) on a healthy link.
    @Volatile private var lastRxMs = SystemClock.elapsedRealtime()
    private var heartbeatMs = 1000L
    private var deadMs = 3000L

    var negotiatedWidth = 0; private set
    var negotiatedHeight = 0; private set
    var negotiatedFps = 0; private set
    /** 1 = AVC, 2 = HEVC. The server decides; we configure the decoder to match. */
    var negotiatedCodec = Protocol.CODEC_AVC; private set

    init {
        socket.tcpNoDelay = true
    }

    /** Blocking HELLO/HELLO_ACK exchange with a 5s deadline. */
    fun handshake(width: Int, height: Int, fps: Int): Boolean {
        return try {
            val result = performClientHandshake(
                socket, input, output, identity, isUsb, Protocol.ROLE_FORWARD,
                width, height, fps) ?: return false
            negotiatedCodec = result.codec
            negotiatedFps = result.fps
            negotiatedWidth = result.width
            negotiatedHeight = result.height
            heartbeatMs = result.heartbeatMs
            deadMs = result.deadMs
            lastRxMs = SystemClock.elapsedRealtime()
            Log.d(tag, "Handshake OK: ${negotiatedWidth}x${negotiatedHeight}@${negotiatedFps} codec=$negotiatedCodec, hb=$heartbeatMs/$deadMs")
            true
        } catch (e: Exception) {
            Log.e(tag, "Handshake failed: ${e.message}")
            false
        }
    }

    fun start() {
        // Decoder first: no reader callback can race ahead of its consumer.
        Thread({ decoderLoop() }, "scln-decoder").apply { isDaemon = true }.start()
        // Daemon: a leaked session must never keep the process alive.
        Thread({ readerLoop() }, "scln-reader").apply { isDaemon = true }.start()
        Thread({ writerLoop() }, "scln-writer").apply { isDaemon = true }.start()
        Thread({ pingerLoop() }, "scln-pinger").apply { isDaemon = true }.start()
        Thread({ watchdogLoop() }, "scln-watchdog").apply { isDaemon = true }.start()
    }

    /** Coordinates are normalized 0..1 relative to the client surface. */
    fun sendInput(action: Int, pointerId: Int, x: Float, y: Float, pressure: Float) {
        val sample = InputSample(action, pointerId, x, y, pressure)
        val payload = ByteArray(Protocol.INPUT_SIZE)
        writeInputSample(payload, 0, sample)
        enqueueInput(buildFrame(Protocol.MSG_INPUT_EVENT, 0, 0, payload), isCritical(action))
        recordInputMessage(1)
    }

    /** Sends every historical/current sample from one MotionEvent in one write. */
    fun sendInputBatch(samples: List<InputSample>) {
        if (samples.isEmpty()) return
        require(samples.size <= (Protocol.MAX_CTRL_PAYLOAD - Protocol.INPUT_BATCH_HEADER_SIZE) / Protocol.INPUT_SIZE) {
            "input batch too large"
        }
        val payload = ByteArray(Protocol.INPUT_BATCH_HEADER_SIZE + samples.size * Protocol.INPUT_SIZE)
        writeShort(payload, 0, samples.size)
        samples.forEachIndexed { index, sample ->
            writeInputSample(payload, Protocol.INPUT_BATCH_HEADER_SIZE + index * Protocol.INPUT_SIZE, sample)
        }
        val critical = samples.any { isCritical(it.action) }
        enqueueInput(buildFrame(Protocol.MSG_INPUT_BATCH, 0, 0, payload), critical)
        recordInputMessage(samples.size)
    }

    fun sendDisplaySelection(target: Int) {
        require(target in 0..2) { "invalid display target" }
        enqueueControl(buildFrame(Protocol.MSG_SELECT_DISPLAY, 0, 0,
            byteArrayOf(target.toByte())))
    }

    /**
     * Tablet -> PC: what the mirror is actually doing.
     *
     * The applied source, profile and encoded geometry ride along because the
     * encoder falls back when a profile is unsupported, and a dashboard that
     * echoed the request instead of the result showed a resolution the tablet
     * had never used.
     */
    fun sendMirrorStatus(
        state: Int,
        source: Int = Protocol.MIRROR_SRC_SCREEN,
        profile: Int = Protocol.MIRROR_PROFILE_SMOOTH,
        width: Int = 0,
        height: Int = 0,
        fps: Int = 0,
    ) {
        val payload = byteArrayOf(
            (if (state != 0) 1 else 0).toByte(),
            source.toByte(),
            profile.toByte(),
            ((width shr 8) and 0xFF).toByte(), (width and 0xFF).toByte(),
            ((height shr 8) and 0xFF).toByte(), (height and 0xFF).toByte(),
            (fps and 0xFF).toByte(),
        )
        enqueueControl(buildFrame(Protocol.MSG_MIRROR_STATUS, 0, 0, payload))
    }

    fun awaitClosed() {
        try {
            closedLatch.await()
            // MainActivity may release the codec after this returns. Waiting
            // here guarantees no decode callback can still enter decoderLock.
            decoderStoppedLatch.await()
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    fun close(reason: String) {
        if (!closed.compareAndSet(false, true)) return
        closeReason = reason
        try { socket.close() } catch (_: Exception) {}
        synchronized(videoHandoff) { videoHandoff.notifyAll() }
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
                val maxLen = if (type == Protocol.MSG_VIDEO_FRAME || type == Protocol.MSG_REV_VIDEO_FRAME) Protocol.MAX_VIDEO_PAYLOAD else Protocol.MAX_CTRL_PAYLOAD
                if (payloadLen > maxLen) { close("oversized frame"); return }
                val payload = ByteArray(payloadLen)
                input.readFully(payload)
                lastRxMs = SystemClock.elapsedRealtime()

                when (type) {
                    Protocol.MSG_VIDEO_FRAME -> enqueueVideo(flags, seq, payload)
                    // put(), not offer(): dropping PONGs under congestion would get
                    // a slow-but-alive link reaped by the server's 3s dead-timer.
                    Protocol.MSG_PING -> enqueueControl(buildFrame(Protocol.MSG_PONG, 0, 0, payload))
                    Protocol.MSG_PONG -> {}
                    Protocol.MSG_MIRROR_REQUEST -> {
                        // PC asks the tablet to start/stop reverse mirror. The
                        // PC never sends MSG_MIRROR_STATUS (the tablet does), so
                        // a status arriving here is a protocol error.
                        // A one-byte payload is the old form (1 start / 0 stop);
                        // anything longer carries the source and profile too.
                        val action = payload.getOrNull(0)?.toInt() ?: 0
                        val src = payload.getOrNull(1)?.toInt() ?: Protocol.MIRROR_SRC_SCREEN
                        val prof = payload.getOrNull(2)?.toInt() ?: Protocol.MIRROR_PROFILE_SMOOTH
                        onMirrorRequest?.invoke(action, src, prof)
                    }
                    Protocol.MSG_MIRROR_STATUS -> { close("mirror status received on client"); return }
                    Protocol.MSG_REV_VIDEO_FRAME -> { close("reverse video on forward session"); return }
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
                output.write(frame.bytes)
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
                enqueueControl(buildFrame(Protocol.MSG_PING, 0, 0, ts))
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

    private fun enqueueVideo(flags: Int, seq: Long, payload: ByteArray) {
        val depth: Int
        synchronized(videoHandoff) {
            pendingVideoBatch.addLast(VideoAccessUnit(flags, seq, payload))
            depth = pendingVideoCount.incrementAndGet()
            if (depth > videoQueueHighWater) videoQueueHighWater = depth
            videoHandoff.notify()
        }

        rxStatFrames++
        rxStatBytes += payload.size
        val now = SystemClock.elapsedRealtime()
        val elapsed = now - rxStatStartedMs
        if (elapsed >= 2_000) {
            Log.i(tag, "video-rx ${rxStatFrames * 1000.0 / elapsed} fps " +
                    "${rxStatBytes * 8.0 / elapsed / 1000.0} Mbit/s " +
                    "queue=$depth high=$videoQueueHighWater")
            rxStatStartedMs = now
            rxStatFrames = 0
            rxStatBytes = 0
            videoQueueHighWater = depth
        }
    }

    private fun decoderLoop() {
        try {
            while (!closed.get()) {
                val batch = synchronized(videoHandoff) {
                    while (pendingVideoBatch.isEmpty() && !closed.get()) {
                        try {
                            videoHandoff.wait(250)
                        } catch (_: InterruptedException) {
                            Thread.currentThread().interrupt()
                            return
                        }
                    }
                    if (closed.get()) return
                    pendingVideoBatch.also { pendingVideoBatch = ArrayDeque() }
                }

                while (batch.isNotEmpty() && !closed.get()) {
                    val au = batch.removeFirst()
                    val started = System.nanoTime()
                    onVideoFrame(au.flags, au.seq, au.payload)
                    decodeStatCallbackNs += System.nanoTime() - started
                    pendingVideoCount.decrementAndGet()
                    if (++decodeStatFrames >= 120) {
                        Log.i(tag, "decode-handoff callback avg " +
                                "${decodeStatCallbackNs / decodeStatFrames / 1000}us " +
                                "queue=${pendingVideoCount.get()}")
                        decodeStatFrames = 0
                        decodeStatCallbackNs = 0
                    }
                }
            }
        } finally {
            synchronized(videoHandoff) { pendingVideoBatch.clear() }
            pendingVideoCount.set(0)
            decoderStoppedLatch.countDown()
        }
    }

    private fun enqueueInput(frame: ByteArray, critical: Boolean) {
        enqueueOutbound(OutboundFrame(frame, droppable = !critical), neverDrop = critical)
    }

    private fun enqueueControl(frame: ByteArray) {
        enqueueOutbound(OutboundFrame(frame, droppable = false), neverDrop = true)
    }

    private fun enqueueOutbound(frame: OutboundFrame, neverDrop: Boolean) {
        synchronized(writeEnqueueLock) {
            if (writeQueue.offer(frame)) return

            // Evict only stale motion/hover batches. A queued DOWN/UP/CANCEL,
            // PING or PONG is a state transition and is never sacrificed.
            val stale = writeQueue.firstOrNull { it.droppable }
            if (stale != null) {
                writeQueue.remove(stale)
                if (writeQueue.offer(frame)) return
            }
            if (neverDrop) writeQueue.put(frame)
        }
    }

    private fun writeInputSample(payload: ByteArray, at: Int, sample: InputSample) {
        payload[at] = sample.action.toByte()
        payload[at + 1] = sample.pointerId.toByte()
        writeInt(payload, at + 2, sample.x.toRawBits())
        writeInt(payload, at + 6, sample.y.toRawBits())
        writeInt(payload, at + 10, sample.pressure.toRawBits())
    }

    private fun isCritical(action: Int): Boolean = action == 0 || action == 1 || action == 3

    private fun recordInputMessage(samples: Int) {
        inputStatMessages++
        inputStatSamples += samples
        if (samples > inputStatMaxBatch) inputStatMaxBatch = samples
        if (inputStatMessages >= 120) {
            Log.i(tag, "input-tx messages=$inputStatMessages samples=$inputStatSamples " +
                    "avg=${inputStatSamples.toDouble() / inputStatMessages} max=$inputStatMaxBatch")
            inputStatMessages = 0
            inputStatSamples = 0
            inputStatMaxBatch = 0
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
