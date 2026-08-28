package com.superclone.client

import android.content.Context
import android.content.pm.PackageManager
import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraAccessException
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.params.StreamConfigurationMap
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.projection.MediaProjection
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Size
import android.view.Surface
import android.view.SurfaceHolder
import androidx.core.content.ContextCompat
import java.util.concurrent.TimeUnit
import kotlin.math.absoluteValue

/**
 * A capture SOURCE feeds a single encoder input surface. Screen and camera are
 * interchangeable behind this interface so the reverse pipeline can switch
 * without reconfiguring the MediaCodec.
 */
interface ReverseSource {
    /** Returns true only once frames are actually flowing to [surface]. */
    fun start(surface: Surface, width: Int, height: Int): Boolean

    /** Releases everything. Safe to call more than once. */
    fun stop()

    /** Short name for logs, e.g. "screen", "camera-front". */
    val label: String

    /**
     * Degrees the receiver must rotate this source's picture by to show it
     * upright: 0, 90, 180 or 270. A screen is always 0; a camera depends on how
     * its sensor is mounted relative to how the device is being held.
     */
    val rotationDegrees: Int get() = 0

    /**
     * The size this source can actually deliver closest to [width] x [height],
     * asked before the encoder is configured.
     *
     * A screen can be captured at whatever size it is asked for. A camera
     * cannot: it offers a fixed list, and configuring the encoder for a size
     * the camera does not have makes the capture session fail outright - which
     * is what "Capture session configuration failed" was, a 1280x800 encoder
     * facing a camera whose nearest offer was 1280x720.
     */
    fun preferredSize(width: Int, height: Int): Size = Size(width, height)
}

/**
 * Wraps the MediaProjection -> VirtualDisplay path that ReverseCapture used to
 * own directly. Keeping it behind ReverseSource lets the camera drive the same
 * encoder surface without touching the drain loop.
 */
class ScreenSource(
    private val projection: MediaProjection,
    private val densityDpi: Int,
    private val callbackHandler: Handler,
) : ReverseSource {
    override val label: String = "screen"

    private val tag = "SuperClone_${label.capitalizeFirst()}"
    private var virtualDisplay: VirtualDisplay? = null

    override fun start(surface: Surface, width: Int, height: Int): Boolean {
        virtualDisplay = projection.createVirtualDisplay(
            "SuperClone-Reverse",
            width,
            height,
            densityDpi,
            DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
            surface,
            null,
            callbackHandler,
        ) ?: run {
            Log.e(tag, "createVirtualDisplay returned null")
            return false
        }
        Log.i(tag, "Started virtual display ${width}x$height")
        return true
    }

    override fun stop() {
        try { virtualDisplay?.release() } catch (_: Exception) {}
        virtualDisplay = null
    }
}

/**
 * Camera2 preview driving the shared encoder surface. start() blocks on the
 * capture session being configured so callers can rely on a true result.
 */
class CameraSource(
    private val context: Context,
    private val facing: Int,
) : ReverseSource {
    override val label: String =
        if (facing == CameraCharacteristics.LENS_FACING_FRONT) "camera-front" else "camera-back"

    @Volatile private var sensorRotation = 0
    override val rotationDegrees: Int get() = sensorRotation

    override fun preferredSize(width: Int, height: Int): Size {
        val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        return try {
            val id = manager.cameraIdList.firstOrNull {
                manager.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING) == facing
            } ?: return Size(width, height)
            val map = manager.getCameraCharacteristics(id)
                .get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
                ?: return Size(width, height)
            chooseSize(map, width, height)
        } catch (_: Exception) {
            Size(width, height)
        }
    }

    private val tag = "SuperClone_${label.split("-").joinToString("") { it.capitalizeFirst() }}"

    @Volatile private var cameraDevice: CameraDevice? = null
    @Volatile private var captureSession: CameraCaptureSession? = null
    // Counted down by onClosed, so stop() can wait for the hardware to be
    // genuinely released rather than merely asked to release.
    @Volatile private var closedLatch: java.util.concurrent.CountDownLatch? = null

    // Camera2 delivers its callbacks on the handler we give it, and start()
    // blocks until the session is configured. Handing it the main looper - as
    // this first did - means the thread waiting for the callback is the same
    // thread that would have to run it, so it waits forever and Android kills
    // the app. Its own thread cannot deadlock against the caller, whichever
    // thread that turns out to be.
    private var cameraThread: HandlerThread? = null
    private var callbackHandler: Handler? = null

    override fun start(surface: Surface, width: Int, height: Int): Boolean {
        val thread = HandlerThread("scln-camera").apply { start() }
        cameraThread = thread
        val handler = Handler(thread.looper)
        callbackHandler = handler

        // The activity owns the permission prompt; we only report the failure so
        // reverse mode degrades instead of crashing on a missing grant.
        if (ContextCompat.checkSelfPermission(context, android.Manifest.permission.CAMERA)
            != PackageManager.PERMISSION_GRANTED
        ) {
            Log.e(tag, "CAMERA permission missing - cannot start")
            stop()
            return false
        }

        val manager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val cameraId = try {
            manager.cameraIdList.firstOrNull { id ->
                manager.getCameraCharacteristics(id)
                    .get(CameraCharacteristics.LENS_FACING) == facing
            }
        } catch (e: CameraAccessException) {
            Log.e(tag, "Cannot enumerate cameras: ${e.message}")
            stop()
            return false
        }

        if (cameraId == null) {
            Log.e(tag, "No camera with facing=$facing")
            stop()
            return false
        }

        val map = try {
            manager.getCameraCharacteristics(cameraId)
                .get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
        } catch (e: CameraAccessException) {
            Log.e(tag, "Cannot read characteristics for $cameraId: ${e.message}")
            stop()
            return false
        }

        if (map == null) {
            Log.e(tag, "StreamConfigurationMap is null for $cameraId")
            stop()
            return false
        }

        val chosen = chooseSize(map, width, height)

        // A camera sensor is mounted at a fixed angle to the device's natural
        // orientation - 90 on this tablet's back camera, 270 on its front - and
        // the frames come out at that angle no matter which way the device is
        // held. Locked to landscape, that lands the picture 180 degrees over
        // when the tablet is held the other way up, which is the "flipped
        // camera" that the screen source never showed.
        //
        // The frames go straight from the camera into the encoder's input
        // surface, so there is nowhere here to turn them. Work out the angle and
        // let the PC apply it: its video processor rotates for free, and doing
        // it there fixes the window and the virtual camera in one place.
        val sensorOrientation = try {
            manager.getCameraCharacteristics(cameraId)
                .get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0
        } catch (_: CameraAccessException) { 0 }
        val deviceDegrees = when (currentDisplayRotation()) {
            Surface.ROTATION_90 -> 90
            Surface.ROTATION_180 -> 180
            Surface.ROTATION_270 -> 270
            else -> 0
        }
        // Anchored to a measurement, not derived from the preview formulas.
        //
        // Those formulas answer "how do I show this camera on the device's own
        // screen", and we are answering something else: how a viewer at a
        // landscape window on another machine should see it. Measured on this
        // tablet - back sensor 90, device at ROTATION_90, held normally - the
        // picture arrived 180 degrees over while the preview formula asked for
        // 0. The sign is what was wrong; the device rotation itself was read
        // correctly (the system reports ROTATION_90 with rotation unlocked, so
        // it is the real physical orientation, not the activity's lock).
        //
        // The front camera keeps the opposite sign, which is the half of this
        // still to be confirmed by eye: it predicts 0 where the old formula
        // predicted 180, so one look at the front camera settles it.
        sensorRotation = cameraQuarterTurns(
            sensorOrientation = sensorOrientation,
            deviceRotationDegrees = deviceDegrees,
            isFront = facing == CameraCharacteristics.LENS_FACING_FRONT,
        ) * 90
        Log.i(
            tag,
            "Requested ${width}x$height, using camera size ${chosen.width}x${chosen.height}, " +
                "sensor=$sensorOrientation device=$deviceDegrees -> rotate $sensorRotation",
        )

        val sessionLatch = java.util.concurrent.CountDownLatch(1)
        var configured = false

        val sessionCallback = object : CameraCaptureSession.StateCallback() {
            override fun onConfigured(session: CameraCaptureSession) {
                try {
                    val request = cameraDevice?.createCaptureRequest(
                        CameraDevice.TEMPLATE_PREVIEW,
                    )?.apply {
                        addTarget(surface)
                        // CONTROL_MODE_AUTO bundles the AE/AWB/AF modes so the
                        // preview stays correctly exposed without manual tuning.
                        set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
                    }?.build()

                    if (request != null) {
                        session.setRepeatingRequest(request, null, callbackHandler)
                        captureSession = session
                        configured = true
                    } else {
                        Log.e(tag, "Failed to build preview request")
                        try { session.close() } catch (_: Exception) {}
                    }
                } catch (e: Exception) {
                    Log.e(tag, "setRepeatingRequest failed: ${e.message}")
                    try { session.close() } catch (_: Exception) {}
                } finally {
                    sessionLatch.countDown()
                }
            }

            override fun onConfigureFailed(session: CameraCaptureSession) {
                Log.e(tag, "Capture session configuration failed")
                try { session.close() } catch (_: Exception) {}
                sessionLatch.countDown()
            }
        }

        closedLatch = java.util.concurrent.CountDownLatch(1)
        val deviceCallback = object : CameraDevice.StateCallback() {
            override fun onClosed(device: CameraDevice) {
                // The hardware is genuinely free only now. stop() waits here.
                closedLatch?.countDown()
            }

            override fun onOpened(device: CameraDevice) {
                cameraDevice = device
                try {
                    device.createCaptureSession(
                        listOf(surface),
                        sessionCallback,
                        callbackHandler,
                    )
                } catch (e: Exception) {
                    Log.e(tag, "createCaptureSession failed: ${e.message}")
                    sessionLatch.countDown()
                }
            }

            override fun onDisconnected(device: CameraDevice) {
                try { device.close() } catch (_: Exception) {}
                cameraDevice = null
                sessionLatch.countDown()
            }

            override fun onError(device: CameraDevice, error: Int) {
                Log.e(tag, "Camera device error $error")
                try { device.close() } catch (_: Exception) {}
                cameraDevice = null
                sessionLatch.countDown()
            }
        }

        try {
            manager.openCamera(cameraId, deviceCallback, callbackHandler)
        } catch (e: CameraAccessException) {
            Log.e(tag, "openCamera failed: ${e.message}")
            stop()
            return false
        } catch (e: SecurityException) {
            Log.e(tag, "openCamera denied (security): ${e.message}")
            stop()
            return false
        }

        // Block until the session callback fires so a true return guarantees
        // frames are already en route to the encoder surface.
        // Bounded: a camera that never answers must fail the start rather than
        // hold the caller indefinitely.
        val answered = try {
            sessionLatch.await(CONFIGURE_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
            false
        }
        if (!answered) Log.e(tag, "camera did not configure within ${CONFIGURE_TIMEOUT_MS}ms")

        if (!answered || !configured) {
            stop()
            return false
        }
        Log.i(tag, "Started $cameraId preview -> encoder surface")
        return true
    }

    override fun stop() {
        // Close the session before the device: a live session holds a reference
        // to the device, so releasing the device first would leak it.
        try { captureSession?.close() } catch (_: Exception) {}
        captureSession = null

        // close() returns immediately and the camera is released later, on the
        // callback thread. Returning here without waiting is why switching
        // between the front and back camera failed: the next open ran while
        // this one still held the hardware, and the service answered
        // CAMERA_IN_USE - "Higher-priority client using camera". Wait for
        // onClosed before telling the caller the camera is free.
        val device = cameraDevice
        cameraDevice = null
        if (device != null) {
            val closed = closedLatch
            try { device.close() } catch (_: Exception) {}
            val done = try {
                closed?.await(CLOSE_TIMEOUT_MS, TimeUnit.MILLISECONDS) ?: true
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt(); false
            }
            if (!done) Log.w(tag, "camera did not report closed within ${CLOSE_TIMEOUT_MS}ms")
        }
        closedLatch = null

        // No further callbacks can arrive now, so the thread that would have
        // run them can go.
        cameraThread?.quitSafely()
        cameraThread = null
        callbackHandler = null
    }

    @Suppress("DEPRECATION")
    private fun currentDisplayRotation(): Int {
        // The context here is the service's, which has no display of its own on
        // older APIs, so go through the window manager rather than assuming.
        val wm = context.getSystemService(Context.WINDOW_SERVICE) as android.view.WindowManager
        return wm.defaultDisplay?.rotation ?: Surface.ROTATION_0
    }

    private companion object {
        const val CONFIGURE_TIMEOUT_MS = 5_000L
        const val CLOSE_TIMEOUT_MS = 3_000L
    }

    /**
     * Picks from the camera's SurfaceHolder-class output sizes. An exact
     * width/height match is preferred; otherwise the nearest by total pixel
     * count wins so we do not force an awkwardly different aspect on the encoder.
     */
    private fun chooseSize(map: StreamConfigurationMap, width: Int, height: Int): Size {
        val sizes = map.getOutputSizes(SurfaceHolder::class.java)
            ?: map.getOutputSizes(android.graphics.SurfaceTexture::class.java)
            ?: return Size(width, height)

        sizes.firstOrNull { it.width == width && it.height == height }?.let { return it }

        val requested = width.toLong() * height
        return sizes.minByOrNull { (it.width.toLong() * it.height - requested).absoluteValue }
            ?: sizes[0]
    }
}

private fun String.capitalizeFirst(): String =
    if (isNotEmpty()) this[0].uppercase() + substring(1) else this
