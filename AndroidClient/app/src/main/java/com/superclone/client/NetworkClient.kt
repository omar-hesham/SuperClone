package com.superclone.client

import android.util.Log
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.Socket
import java.util.concurrent.atomic.AtomicBoolean

class NetworkClient(private val host: String, private val port: Int) {
    private val TAG = "SuperClone_Network"
    private var socket: Socket? = null
    private var inputStream: DataInputStream? = null
    private var outputStream: DataOutputStream? = null
    private val isRunning = AtomicBoolean(false)
    private var thread: Thread? = null

    var onFrameReceived: ((ByteArray) -> Unit)? = null

    fun start() {
        if (isRunning.get()) return
        isRunning.set(true)
        thread = Thread {
            try {
                Log.d(TAG, "Connecting to $host:$port")
                socket = Socket(host, port)
                inputStream = DataInputStream(socket!!.getInputStream())
                outputStream = DataOutputStream(socket!!.getOutputStream())
                
                Log.d(TAG, "Connected! Waiting for frames...")
                while (isRunning.get()) {
                    // Read length prefix
                    val length = inputStream!!.readInt()
                    if (length > 0 && length < 10_000_000) { // Sanity check max 10MB frame
                        val buffer = ByteArray(length)
                        inputStream!!.readFully(buffer)
                        onFrameReceived?.invoke(buffer)
                    }
                }
            } catch (e: Exception) {
                Log.e(TAG, "Network error: ${e.message}")
            } finally {
                stop()
            }
        }
        thread?.start()
    }

    fun sendInputEvent(x: Float, y: Float, pressure: Float, action: Int) {
        if (!isRunning.get() || outputStream == null) return
        Thread {
            try {
                // simple protocol: action(4), x(4), y(4), pressure(4)
                outputStream?.writeInt(action)
                outputStream?.writeFloat(x)
                outputStream?.writeFloat(y)
                outputStream?.writeFloat(pressure)
                outputStream?.flush()
            } catch (e: Exception) {
                Log.e(TAG, "Failed to send input: ${e.message}")
            }
        }.start()
    }

    fun stop() {
        isRunning.set(false)
        try {
            socket?.close()
        } catch (e: Exception) {
            // Ignore
        }
        socket = null
        inputStream = null
        outputStream = null
    }
}
