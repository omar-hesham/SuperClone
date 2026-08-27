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

/**
 * Independent tablet-to-PC session. It owns its socket, threads and bounded
 * droppable video queue; no reverse access unit can enter the forward pen
 * session's writer or its 256-entry queue.
 */
class ReverseProtocolSession(
    private val socket: Socket,
    private val identity: PairingIdentity,
    private val isUsb: Boolean,
) {
    private val input = DataInputStream(BufferedInputStream(socket.getInputStream(), 64 * 1024))
    private val output = DataOutputStream(BufferedOutputStream(socket.getOutputStream(), 64 * 1024))
    private val closed = AtomicBoolean(false)
    private val closedLatch = CountDownLatch(1)
    private val sequence = AtomicInteger(0)
    private val controlQueue = LinkedBlockingQueue<ByteArray>()
    private val videoQueue = ArrayBlockingQueue<ByteArray>(8)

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

    /** Drops the oldest queued AU instead of ever blocking a capture/drain thread. */
    fun sendVideo(accessUnit: ByteArray, flags: Int = 0): Boolean {
        if (closed.get() || accessUnit.size > Protocol.MAX_VIDEO_PAYLOAD) return false
        val frame = buildFrame(Protocol.MSG_REV_VIDEO_FRAME, flags, sequence.getAndIncrement(), accessUnit)
        if (videoQueue.offer(frame)) return true
        videoQueue.poll()
        return videoQueue.offer(frame)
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
                    Protocol.MSG_PING -> controlQueue.put(buildFrame(Protocol.MSG_PONG, 0, 0, payload))
                    Protocol.MSG_PONG -> Unit
                    Protocol.MSG_REJECT -> return close("rejected by server")
                    Protocol.MSG_DISCONNECT -> return close("server disconnected")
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
                val frame = controlQueue.poll() ?: videoQueue.poll(250, TimeUnit.MILLISECONDS) ?: continue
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
                val now = System.currentTimeMillis()
                val payload = ByteArray(8) { index -> (now ushr ((7 - index) * 8)).toByte() }
                controlQueue.put(buildFrame(Protocol.MSG_PING, 0, 0, payload))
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
