package com.superclone.client.connection

import android.util.Log
import com.superclone.client.protocol.ProtocolSession
import com.superclone.client.protocol.InputSample
import com.superclone.client.protocol.PairingIdentity
import com.superclone.client.protocol.Protocol
import com.superclone.client.transport.Transport
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.random.Random

/**
 * Drives the retry loop: each round walks the transport list in priority order
 * (USB first, Wi-Fi fallback), holds a session until it dies, then backs off
 * with exponential delay + jitter. A stable session (>10s) resets the backoff
 * and earns one immediate reconnect attempt.
 */
class ConnectionManager(
    private val transportsProvider: () -> List<Transport>,
    private val requestWidth: Int,
    private val requestHeight: Int,
    private val requestFps: Int,
    private val pairingIdentity: PairingIdentity,
    private val listener: Listener,
) {
    interface Listener {
        fun onState(state: ConnectionState, detail: String)
        fun onConnected(transportName: String, width: Int, height: Int, fps: Int, codec: Int)
        fun onVideoFrame(flags: Int, seq: Long, payload: ByteArray)
        fun onMirrorRequest(revision: Int, mode: Int, profile: Int)
    }

    private val tag = "SuperClone_ConnMgr"
    private val running = AtomicBoolean(false)
    @Volatile private var session: ProtocolSession? = null
    private var thread: Thread? = null
    private val backoffSteps = longArrayOf(500, 1000, 2000, 4000, 8000)

    fun start() {
        if (!running.compareAndSet(false, true)) return
        thread = Thread({ loop() }, "scln-connmgr").apply { isDaemon = true }.also { it.start() }
    }

    fun stop() {
        running.set(false)
        session?.close("stopped by user")
        thread?.interrupt()
        try { thread?.join(1500) } catch (_: InterruptedException) { Thread.currentThread().interrupt() }
        thread = null
    }

    fun sendInputBatch(samples: List<InputSample>) {
        session?.takeIf { it.isAlive }?.sendInputBatch(samples)
    }

    fun sendDisplaySelection(target: Int) {
        session?.takeIf { it.isAlive }?.sendDisplaySelection(target)
    }

    // Defaults reproduce the old one-argument "stopped, nothing else known"
    // convenience call: a bare `sendMirrorStatus(revision)` now reports
    // forward mode, stopped, no reason, unsolicited - same meaning the old
    // `sendMirrorStatus(0)` carried before the wire format grew a revision
    // and a result/reason pair.
    fun sendMirrorStatus(
        revision: Int,
        mode: Int = Protocol.MIRROR_MODE_FORWARD,
        profile: Int = Protocol.MIRROR_PROFILE_SMOOTH,
        width: Int = 0,
        height: Int = 0,
        fps: Int = 0,
        quarterTurns: Int = 0,
        result: Int = Protocol.MIRROR_RESULT_STOPPED,
        reason: Int = Protocol.MIRROR_REASON_NONE,
        unsolicited: Boolean = true,
    ) {
        session?.takeIf { it.isAlive }
            ?.sendMirrorStatus(revision, mode, profile, width, height, fps, quarterTurns, result, reason, unsolicited)
    }

    private fun loop() {
        var backoffIdx = 0
        while (running.get()) {
            var hadStableSession = false

            for (transport in transportsProvider()) {
                if (!running.get()) return
                listener.onState(ConnectionState.CONNECTING, transport.name)

                val socket = try {
                    transport.connect()
                } catch (e: Exception) {
                    Log.d(tag, "${transport.name} connect failed: ${e.message}")
                    continue
                }

                // stop() can land while we were blocked inside connect() (up to 3s)
                // or handshake() (up to 5s) - without these re-checks the worker
                // would adopt a ghost session streaming into a dead Activity.
                if (!running.get()) {
                    try { socket.close() } catch (_: Exception) {}
                    return
                }

                val s = ProtocolSession(socket, pairingIdentity, transport.isUsb,
                    onVideoFrame = { flags, seq, payload -> listener.onVideoFrame(flags, seq, payload) },
                    onMirrorRequest = { rev, mode, prof -> listener.onMirrorRequest(rev, mode, prof) })
                if (!s.handshake(requestWidth, requestHeight, requestFps)) {
                    s.close("handshake failed")
                    continue
                }
                if (!running.get()) {
                    s.close("stopped during handshake")
                    return
                }

                session = s
                if (!running.get()) { // stop() raced the assignment above
                    s.close("stopped")
                    session = null
                    return
                }
                listener.onConnected(transport.name, s.negotiatedWidth, s.negotiatedHeight, s.negotiatedFps, s.negotiatedCodec)
                listener.onState(ConnectionState.STREAMING, transport.name)

                val startedAt = System.currentTimeMillis()
                s.start()
                s.awaitClosed()
                session = null

                hadStableSession = System.currentTimeMillis() - startedAt > 10_000
                listener.onState(ConnectionState.DISCONNECTED, s.closeReason)
                break // restart priority walk from the top so USB gets first chance again
            }

            if (!running.get()) return

            if (hadStableSession) {
                backoffIdx = 0
                continue // one immediate reconnect attempt after a stable session drops
            }

            val delay = backoffSteps[minOf(backoffIdx, backoffSteps.size - 1)] + Random.nextLong(0, 250)
            listener.onState(ConnectionState.BACKOFF, "retry in ${delay}ms")
            try {
                Thread.sleep(delay)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                return
            }
            backoffIdx = minOf(backoffIdx + 1, backoffSteps.size - 1)
        }
    }
}
