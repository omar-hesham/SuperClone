package com.superclone.client

import android.annotation.SuppressLint
import android.app.AlertDialog
import android.content.SharedPreferences
import android.graphics.Color
import android.os.Bundle
import android.text.InputType
import android.view.Gravity
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowManager
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import com.superclone.client.connection.ConnectionManager
import com.superclone.client.connection.ConnectionState
import com.superclone.client.protocol.Protocol
import com.superclone.client.transport.Transport
import com.superclone.client.transport.UsbAdbTransport
import com.superclone.client.transport.WifiTransport
import java.util.concurrent.Executors

class MainActivity : AppCompatActivity(), SurfaceHolder.Callback {

    private lateinit var surfaceView: SurfaceView
    private lateinit var statusText: TextView
    private lateinit var prefs: SharedPreferences
    private var connectionManager: ConnectionManager? = null
    private var videoDecoder: VideoDecoder? = null
    private val decoderLock = Any()
    private var negotiatedWidth = 2456  // MatePad 11.5 native panel
    private var negotiatedHeight = 1600
    private var syntheticCount = 0L
    // Manager teardown blocks up to join(1500) - never on the UI thread (ANR).
    private val teardownExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "scln-teardown").apply { isDaemon = true }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = getSharedPreferences("superclone", MODE_PRIVATE)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val root = FrameLayout(this)
        surfaceView = SurfaceView(this)
        root.addView(surfaceView, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))

        statusText = TextView(this).apply {
            setBackgroundColor(Color.argb(180, 0, 0, 0))
            setTextColor(Color.WHITE)
            textSize = 16f
            setPadding(48, 32, 48, 32)
            gravity = Gravity.CENTER
            text = "Starting..."
            setOnClickListener { showWifiDialog() }
        }
        root.addView(statusText, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.CENTER))

        setContentView(root)
        enterImmersiveMode()
        surfaceView.holder.addCallback(this)
        updateStatus("Waiting for surface...", visible = true)
    }

    @Suppress("DEPRECATION")
    private fun enterImmersiveMode() {
        window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                or View.SYSTEM_UI_FLAG_FULLSCREEN
                or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_LAYOUT_STABLE)
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        val manager = ConnectionManager(
            transportsProvider = {
                val transports = mutableListOf<Transport>(UsbAdbTransport())
                prefs.getString("wifi_host", null)?.takeIf { it.isNotBlank() }?.let {
                    transports.add(WifiTransport(it))
                }
                transports
            },
            requestWidth = 2456, requestHeight = 1600, requestFps = 60,
            listener = object : ConnectionManager.Listener {
                override fun onState(state: ConnectionState, detail: String) {
                    when (state) {
                        ConnectionState.STREAMING ->
                            updateStatus("Connected: $detail", visible = false)
                        ConnectionState.CONNECTING ->
                            updateStatus("Connecting: $detail ...", visible = true)
                        ConnectionState.DISCONNECTED -> {
                            stopDecoder()
                            syntheticCount = 0
                            updateStatus("Disconnected: $detail", visible = true)
                        }
                        ConnectionState.BACKOFF ->
                            updateStatus("Plug in USB (or tap to set Wi-Fi IP)\n$detail", visible = true)
                        ConnectionState.IDLE ->
                            updateStatus("Idle", visible = true)
                    }
                }

                override fun onConnected(transportName: String, width: Int, height: Int, fps: Int) {
                    negotiatedWidth = width
                    negotiatedHeight = height
                    runOnUiThread { applyAspectRatio(width, height) }
                }

                override fun onVideoFrame(flags: Int, seq: Long, payload: ByteArray) {
                    if (flags and Protocol.FLAG_VIDEO_SYNTHETIC != 0) {
                        val n = ++syntheticCount
                        if (n % 60 == 0L) updateStatus("Transport test: $n frames received", visible = true)
                        return
                    }
                    // decodeFrame stays INSIDE the lock: releasing the codec
                    // concurrently with an in-flight decode is a native
                    // use-after-free on several vendor HALs (Huawei included).
                    synchronized(decoderLock) {
                        val decoder = videoDecoder ?: VideoDecoder(
                            surfaceView.holder.surface, negotiatedWidth, negotiatedHeight)
                            .also { it.start(); videoDecoder = it }
                        decoder.decodeFrame(payload, flags and Protocol.FLAG_VIDEO_CONFIG != 0)
                    }
                }
            })
        connectionManager = manager
        manager.start()
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {}

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        val manager = connectionManager
        connectionManager = null
        teardownExecutor.execute { manager?.stop() }
        // Decoder teardown stays synchronous: the surface is invalid once we
        // return, and the lock guarantees no decode is in flight afterwards.
        stopDecoder()
    }

    override fun onDestroy() {
        super.onDestroy()
        teardownExecutor.shutdown()
    }

    private fun stopDecoder() {
        synchronized(decoderLock) {
            videoDecoder?.stop()
            videoDecoder = null
        }
    }

    /**
     * Sizes the SurfaceView to the stream's aspect ratio, centered (letterbox).
     * Without this a 16:9 desktop gets stretched onto the 2456x1600 panel and
     * "loses" its true proportions.
     */
    private fun applyAspectRatio(videoWidth: Int, videoHeight: Int) {
        val parent = surfaceView.parent as? View ?: return
        if (parent.width == 0 || parent.height == 0) {
            parent.post { applyAspectRatio(videoWidth, videoHeight) }
            return
        }
        if (videoWidth <= 0 || videoHeight <= 0) return
        val videoAspect = videoWidth.toFloat() / videoHeight
        val parentAspect = parent.width.toFloat() / parent.height
        val (w, h) = if (parentAspect > videoAspect) {
            (parent.height * videoAspect).toInt() to parent.height
        } else {
            parent.width to (parent.width / videoAspect).toInt()
        }
        surfaceView.layoutParams = FrameLayout.LayoutParams(w, h, Gravity.CENTER)
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(event: MotionEvent?): Boolean {
        event?.let {
            // Normalize against the (letterboxed) video area, not the full panel,
            // so a pen stroke lands exactly where it appears on screen.
            val w = surfaceView.width.coerceAtLeast(1).toFloat()
            val h = surfaceView.height.coerceAtLeast(1).toFloat()
            val nx = ((it.x - surfaceView.x) / w).coerceIn(0f, 1f)
            val ny = ((it.y - surfaceView.y) / h).coerceIn(0f, 1f)
            connectionManager?.sendInput(it.actionMasked, it.getPointerId(0), nx, ny, it.pressure)
        }
        return super.onTouchEvent(event)
    }

    private fun updateStatus(message: String, visible: Boolean) {
        runOnUiThread {
            statusText.text = message
            statusText.visibility = if (visible) View.VISIBLE else View.GONE
        }
    }

    private fun showWifiDialog() {
        val field = EditText(this).apply {
            inputType = InputType.TYPE_CLASS_TEXT
            hint = "PC IP address, e.g. 192.168.1.10"
            setText(prefs.getString("wifi_host", ""))
        }
        AlertDialog.Builder(this)
            .setTitle("Wi-Fi fallback")
            .setMessage("Used only when the USB cable is not available.")
            .setView(field)
            .setPositiveButton("Save") { _, _ ->
                prefs.edit().putString("wifi_host", field.text.toString().trim()).apply()
            }
            .setNegativeButton("Cancel", null)
            .show()
    }
}
