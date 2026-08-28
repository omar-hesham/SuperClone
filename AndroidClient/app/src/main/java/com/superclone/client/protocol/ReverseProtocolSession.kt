package com.superclone.client.protocol

import android.os.SystemClock
import android.util.Log
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.Socket
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.CountDownLatch
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * Independent tablet-to-PC session. It owns its socket, threads and bounded
 * droppable video queue; no reverse access unit can enter the forward pen
 * session's writer or its 256-entry queue.
 */
class ReverseProtocolSession(
    private val socket: Socket,
    private val identity: PairingIdentity,
    private val isUsb: Boolean,
    private val onControl: ((Int) -> Unit)? = null,
) {
    private val input = DataInputStream(BufferedInputStream(socket.getInputStream(), 64 * 1024))
    private val output = DataOutputStream(BufferedOutputStream(socket.getOutputStream(), 64 * 1024))
    private val closed = AtomicBoolean(false)
    private val closedLatch = CountDownLatch(1)
    private val sequence = AtomicInteger(0)
    private data class ControlFrame(val bytes: ByteArray, val flushed: CountDownLatch? = null)
    private data class VideoFrame(val bytes: ByteArray, val keyframe: Boolean)
    private val controlQueue = LinkedBlockingQueue<ControlFrame>()
    private val videoQueue = ArrayBlockingQueue<VideoFrame>(8)
    private val droppedFrames = AtomicLong(0)
    private val droppedGops = AtomicLong(0)

    @Volatile var closeReason: String = "closed"; private set
    @Volatile private var lastRxMs = SystemClock.elapsedRealtime()
    private var heartbeatMs = 1000L
    private var deadMs = 3000L

    init { socket.tcpNoDelay = true }

    fun handshake(): Boolean {
        return try {
            val result = performClientHandshake(
                socket, input, output, identity, isUsb, Protocol.ROLE_REVERSE,
                16, 16, 30) ?: return false
            heartbeatMs = result.heartbeatMs
            deadMs = result.deadMs
            lastRxMs = SystemClock.elapsedRealtime()
            true
        } catch (e: Exception) {
            Log.e("SuperClone_Reverse", "Handshake failed: ${e.message}")
            false
        }
    }

    fun start() {
        Thread({ readerLoop() }, "scln-reverse-reader").apply { isDaemon = true }.start()
        Thread({ writerLoop() }, "scln-reverse-writer").apply { isDaemon = true }.start()
        Thread({ pingerLoop() }, "scln-reverse-pinger").apply { isDaemon = true }.start()
        Thread({ watchdogLoop() }, "scln-reverse-watchdog").apply { isDaemon = true }.start()
    }

    /**
     * Sheds whole GOPs rather than individual frames, and never blocks the
     * encoder drain thread.
     *
     * Removing one P-frame from the middle of the queue leaves its dependents
     * behind, referencing a picture the PC will never receive. The PC then
     * detects the sequence gap, flushes its decoder and asks for a new IDR - so
     * the frame we "saved" is lost anyway, plus a round trip and everything
     * decoded in between. Dropping forward to the next keyframe costs the same
     * pictures without the recovery.
     */
    fun sendVideo(accessUnit: ByteArray, flags: Int = 0): Boolean {
        if (closed.get() || accessUnit.size > Protocol.MAX_VIDEO_PAYLOAD) return false
        val keyframe = flags and Protocol.FLAG_VIDEO_CONFIG != 0
        val frame = VideoFrame(
            buildFrame(Protocol.MSG_REV_VIDEO_FRAME, flags, sequence.getAndIncrement(), accessUnit),
            keyframe,
        )
        if (videoQueue.offer(frame)) return true

        // Full. Discard the oldest GOP: everything ahead of the next keyframe,
        // which is a self-contained group whose loss orphans nothing after it.
        val queued = videoQueue.toList()
        // Index into the queue of the keyframe that starts the *next* group.
        // Searching past the head keeps a queue whose head is itself a keyframe
        // from matching at once and dropping nothing.
        val nextKeyframeAt = queued.drop(1).indexOfFirst { it.keyframe }
        val shed = if (nextKeyframeAt >= 0) nextKeyframeAt + 1 else queued.size
        repeat(shed) { videoQueue.poll() }
        droppedGops.incrementAndGet()
        droppedFrames.addAndGet(shed.toLong())
        if (nextKeyframeAt < 0 && !keyframe) {
            // One incomplete GOP and nothing to fall back on, so the queue is
            // now empty mid-group. The PC's gap detection will ask for an IDR.
            Log.w("SuperClone_Reverse", "Queue full mid-GOP - shed $shed frames, awaiting IDR")
        }
        return videoQueue.offer(frame)
    }

    /** Shed counters, so a backlog shows up as a number instead of a hunch. */
    fun droppedFrameCount(): Long = droppedFrames.get()
    fun droppedGopCount(): Long = droppedGops.get()

    fun sendControl(reason: Int, detail: String, waitForFlushMs: Long = 0): Boolean {
        if (closed.get()) return false
        val source = detail.toByteArray(Charsets.UTF_8)
        val text = source.copyOfRange(0, source.size.coerceAtMost(1023))
        val payload = ByteArray(1 + text.size)
        payload[0] = reason.toByte()
        text.copyInto(payload, 1)
        val latch = if (waitForFlushMs > 0) CountDownLatch(1) else null
        controlQueue.offer(ControlFrame(buildFrame(Protocol.MSG_REV_CONTROL, 0, 0, payload), latch))
        return latch == null || try {
            latch.await(waitForFlushMs, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
            false
        }
    }

    fun awaitClosed() {
        try { closedLatch.await() } catch (_: InterruptedException) { Thread.currentThread().interrupt() }
    }

    fun close(reason: String) {
        if (!closed.compareAndSet(false, true)) return
        closeReason = reason
        try { socket.close() } catch (_: Exception) {}
        closedLatch.countDown()
    }

    val isAlive: Boolean get() = !closed.get()

    private fun readerLoop() {
        try {
            while (!closed.get()) {
                val frameLen = input.readInt()
                if (frameLen < Protocol.FRAME_HEADER_TAIL) return close("malformed frame")
                val type = input.readUnsignedByte()
                input.readUnsignedByte()
                input.readInt()
                val payloadLen = frameLen - Protocol.FRAME_HEADER_TAIL
                val maxLen = if (type == Protocol.MSG_VIDEO_FRAME || type == Protocol.MSG_REV_VIDEO_FRAME)
                    Protocol.MAX_VIDEO_PAYLOAD else Protocol.MAX_CTRL_PAYLOAD
                if (payloadLen > maxLen) return close("oversized frame")
                val payload = ByteArray(payloadLen)
                input.readFully(payload)
                lastRxMs = SystemClock.elapsedRealtime()
                when (type) {
                    Protocol.MSG_PING -> controlQueue.put(ControlFrame(buildFrame(Protocol.MSG_PONG, 0, 0, payload)))
                    Protocol.MSG_PONG -> Unit
                    Protocol.MSG_REJECT -> return close("rejected by server")
                    Protocol.MSG_DISCONNECT -> return close("server disconnected")
                    Protocol.MSG_REV_CONTROL -> {
                        if (payload.isNotEmpty()) {
                            val cmd = payload[0].toInt() and 0xFF
                            if (cmd == 0x10) {
                                onControl?.invoke(cmd)
                            } else {
                                Log.w("SuperClone_Reverse", "Ignored unknown reverse control command: 0x${cmd.toString(16)}")
                            }
                        }
                    }
                    else -> return close("message $type is invalid on reverse session")
                }
            }
        } catch (e: Exception) {
            close("connection lost: ${e.message}")
        }
    }

    private fun writerLoop() {
        try {
            while (!closed.get()) {
                val control = controlQueue.poll()
                val frame = control?.bytes ?: videoQueue.poll(250, TimeUnit.MILLISECONDS)?.bytes ?: continue
                output.write(frame)
                output.flush()
                control?.flushed?.countDown()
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
                val now = System.currentTimeMillis()
                val payload = ByteArray(8) { index -> (now ushr ((7 - index) * 8)).toByte() }
                controlQueue.put(ControlFrame(buildFrame(Protocol.MSG_PING, 0, 0, payload)))
            }
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    private fun watchdogLoop() {
        try {
            while (!closed.get()) {
                Thread.sleep(500)
                if (SystemClock.elapsedRealtime() - lastRxMs > deadMs) return close("heartbeat timeout")
            }
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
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
}
