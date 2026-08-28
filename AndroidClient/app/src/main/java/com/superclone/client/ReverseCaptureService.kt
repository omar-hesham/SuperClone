package com.superclone.client

import android.app.Activity
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.media.projection.MediaProjectionManager
import android.os.Binder
import android.os.Build
import android.os.IBinder
import androidx.core.app.NotificationCompat
import com.superclone.client.connection.ReverseConnectionManager
import com.superclone.client.protocol.PairingIdentity
import com.superclone.client.protocol.Protocol
import com.superclone.client.transport.Transport
import com.superclone.client.transport.UsbAdbTransport
import com.superclone.client.transport.WifiTransport

/** Owns the target-34 mediaProjection foreground lifetime and reverse socket. */
class ReverseCaptureService : Service() {
    interface Listener {
        fun onCaptureState(active: Boolean, detail: String)
    }

    inner class LocalBinder : Binder() {
        val service: ReverseCaptureService get() = this@ReverseCaptureService
    }

    private val binder = LocalBinder()
    private var listener: Listener? = null
    private var capture: ReverseCapture? = null
    private var connectionManager: ReverseConnectionManager? = null
    private var foreground = false

    val isCapturing: Boolean get() = capture?.isRunning == true

    override fun onBind(intent: Intent?): IBinder = binder

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_PREPARE) ensureForeground()
        return START_NOT_STICKY
    }

    fun setListener(value: Listener?) {
        listener = value
        value?.onCaptureState(isCapturing, if (isCapturing) "Mirror active" else "Mirror off")
    }

    /** What the mirror is currently delivering, for the status the PC believes. */
    val appliedProfile: Int get() = capture?.appliedProfile ?: Protocol.MIRROR_PROFILE_SMOOTH
    val appliedSource: Int get() = capture?.appliedSource ?: ReverseCapture.SOURCE_SCREEN
    val appliedWidth: Int get() = capture?.appliedWidth ?: 0
    val appliedHeight: Int get() = capture?.appliedHeight ?: 0
    val appliedFps: Int get() = capture?.appliedFps ?: 0
    val appliedRotation: Int get() = capture?.appliedRotation ?: 0

    /**
     * Changes quality or capture source on a running mirror. Returns false if
     * nothing is running or the new configuration could not be applied - the
     * caller reports what is actually live, not what was asked for.
     */
    fun reconfigure(mirrorProfile: Int, mirrorSource: Int): Boolean =
        capture?.reconfigure(mirrorProfile, mirrorSource) ?: false

    fun startCapture(
        resultCode: Int,
        data: Intent,
        mirrorProfile: Int = Protocol.MIRROR_PROFILE_SMOOTH,
        mirrorSource: Int = ReverseCapture.SOURCE_SCREEN,
    ): Boolean {
        if (isCapturing) return true
        if (resultCode != Activity.RESULT_OK) return false
        ensureForeground()

        val prefs = getSharedPreferences("superclone", Context.MODE_PRIVATE)
        val manager = ReverseConnectionManager(
            transportsProvider = {
                val transports = mutableListOf<Transport>(UsbAdbTransport())
                prefs.getString("wifi_host", null)?.takeIf { it.isNotBlank() }?.let {
                    transports.add(WifiTransport(it))
                }
                transports
            },
            identity = PairingIdentity(prefs),
            listener = object : ReverseConnectionManager.Listener {
                override fun onSessionStarted(generation: Int) {
                    capture?.onSessionGeneration(generation)
                }

                override fun onSessionStopped(reason: String) = Unit
                override fun onRequestIdr() {
                    capture?.requestIdr()
                }
            },
        )
        connectionManager = manager
        manager.start()

        val projectionManager = getSystemService(MediaProjectionManager::class.java)
        val projection = projectionManager.getMediaProjection(resultCode, data)
        val candidate = ReverseCapture(
            projection,
            manager,
            resources.displayMetrics,
            onStopped = { detail ->
                capture = null
                connectionManager = null
                listener?.onCaptureState(false, detail)
                finishForeground()
            },
            // The camera source reaches CameraManager through this; the service
            // outlives the activity, so it is the right Context to hand over.
            context = applicationContext,
        )
        capture = candidate
        if (!candidate.start(mirrorProfile, mirrorSource)) {
            capture = null
            manager.stop(Protocol.REV_STOP_CAPTURE_ERROR, "Reverse capture failed to start")
            connectionManager = null
            listener?.onCaptureState(false, "Reverse capture failed to start")
            finishForeground()
            return false
        }
        if (manager.currentGeneration > 0) candidate.onSessionGeneration(manager.currentGeneration)
        listener?.onCaptureState(true, "Mirror active")
        return true
    }

    fun stopCapture(reasonCode: Int, detail: String) {
        val active = capture
        if (active != null) {
            active.stop(reasonCode, detail)
        } else {
            connectionManager?.stop(reasonCode, detail)
            connectionManager = null
            listener?.onCaptureState(false, detail)
            finishForeground()
        }
    }

    override fun onDestroy() {
        listener = null
        capture?.stop(Protocol.REV_STOP_ACTIVITY, "Capture service destroyed")
        capture = null
        connectionManager?.stop(Protocol.REV_STOP_ACTIVITY, "Capture service destroyed")
        connectionManager = null
        super.onDestroy()
    }

    private fun ensureForeground() {
        if (foreground) return
        val channelId = "superclone_reverse_capture"
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            getSystemService(NotificationManager::class.java).createNotificationChannel(
                NotificationChannel(
                    channelId,
                    "Tablet mirroring",
                    NotificationManager.IMPORTANCE_LOW,
                ),
            )
        }
        val launch = Intent(this, MainActivity::class.java)
        val pending = PendingIntent.getActivity(
            this,
            0,
            launch,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val notification = NotificationCompat.Builder(this, channelId)
            .setSmallIcon(android.R.drawable.stat_sys_upload)
            .setContentTitle("SuperClone - Mirror to PC")
            .setContentText("Your tablet screen is being captured")
            .setOngoing(true)
            .setContentIntent(pending)
            .build()
        startForeground(NOTIFICATION_ID, notification)
        foreground = true
    }

    private fun finishForeground() {
        if (foreground) stopForeground(STOP_FOREGROUND_REMOVE)
        foreground = false
        stopSelf()
    }

    companion object {
        const val ACTION_PREPARE = "com.superclone.client.PREPARE_REVERSE_CAPTURE"
        private const val NOTIFICATION_ID = 0x5343
    }
}
