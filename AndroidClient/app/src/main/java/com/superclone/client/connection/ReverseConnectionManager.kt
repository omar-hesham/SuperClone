package com.superclone.client.connection

import android.util.Log
import com.superclone.client.protocol.PairingIdentity
import com.superclone.client.protocol.ReverseProtocolSession
import com.superclone.client.transport.Transport
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.random.Random

/** Reconnect owner for the entirely separate reverse-role socket/session. */
class ReverseConnectionManager(
    private val transportsProvider: () -> List<Transport>,
    private val identity: PairingIdentity,
    private val listener: Listener? = null,
) {
    interface Listener {
        fun onSessionStarted(generation: Int)
        fun onSessionStopped(reason: String)
        fun onRequestIdr()
    }

    private val running = AtomicBoolean(false)
    @Volatile private var session: ReverseProtocolSession? = null
    private var thread: Thread? = null
    @Volatile private var generation = 0

    fun start() {
        if (!running.compareAndSet(false, true)) return
        thread = Thread({ loop() }, "scln-reverse-connmgr").apply { isDaemon = true }.also { it.start() }
    }

    fun stop(reasonCode: Int = 0, reason: String = "stopped") {
        running.set(false)
        session?.let {
            if (reasonCode != 0) it.sendControl(reasonCode, reason, 250)
            it.close(reason)
        }
        thread?.interrupt()
        try { thread?.join(1500) } catch (_: InterruptedException) { Thread.currentThread().interrupt() }
        thread = null
    }

    fun sendVideo(accessUnit: ByteArray, flags: Int = 0): Boolean =
        session?.takeIf { it.isAlive }?.sendVideo(accessUnit, flags) ?: false

    val hasSession: Boolean get() = session?.isAlive == true

    // Frames the send queue had to shed, so a tablet-side backlog shows up in
    // the log instead of only as missing pictures at the far end.
    val droppedFrames: Long get() = session?.droppedFrameCount() ?: 0
    val droppedGops: Long get() = session?.droppedGopCount() ?: 0
    val currentGeneration: Int get() = generation

    private fun loop() {
        var backoff = 500L
        while (running.get()) {
            for (transport in transportsProvider()) {
                if (!running.get()) return
                val socket = try { transport.connect() } catch (_: Exception) { continue }
                if (!running.get()) { socket.close(); return }
                val candidate = ReverseProtocolSession(socket, identity, transport.isUsb) { cmd ->
                    if (cmd == 0x10) listener?.onRequestIdr()
                }
                if (!candidate.handshake()) { candidate.close("handshake failed"); continue }
                session = candidate
                generation += 1
                listener?.onSessionStarted(generation)
                candidate.start()
                candidate.awaitClosed()
                session = null
                Log.i("SuperClone_Reverse", "Session ended: ${candidate.closeReason}")
                listener?.onSessionStopped(candidate.closeReason)
                break
            }
            if (!running.get()) return
            try { Thread.sleep(backoff + Random.nextLong(0, 250)) }
            catch (_: InterruptedException) { Thread.currentThread().interrupt(); return }
            backoff = (backoff * 2).coerceAtMost(8000L)
        }
    }
}
