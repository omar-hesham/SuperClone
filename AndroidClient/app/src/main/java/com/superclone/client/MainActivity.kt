package com.superclone.client

import android.annotation.SuppressLint
import android.app.Activity
import android.app.AlertDialog
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.SharedPreferences
import android.graphics.Color
import android.graphics.PixelFormat
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.media.projection.MediaProjectionManager
import android.util.Log
import android.text.InputType
import android.view.Gravity
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowManager
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.activity.result.contract.ActivityResultContracts
import com.superclone.client.connection.ConnectionManager
import com.superclone.client.connection.ConnectionState
import com.superclone.client.protocol.Protocol
import com.superclone.client.protocol.InputSample
import com.superclone.client.protocol.PairingIdentity
import com.superclone.client.transport.Transport
import com.superclone.client.transport.UsbAdbTransport
import com.superclone.client.transport.WifiTransport
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

class MainActivity : AppCompatActivity(), SurfaceHolder.Callback {

    private lateinit var surfaceView: SurfaceView
    private lateinit var statusText: TextView
    private lateinit var displayButton: TextView
    private lateinit var displayMenu: LinearLayout
    private lateinit var mirrorButton: TextView
    private val overlayHandler = Handler(Looper.getMainLooper())
    private val hideDisplayMenu = Runnable { displayMenu.visibility = View.GONE }
    // Local pen feedback. Front-buffered when the device supports it (the
    // whole point: skip the vsync wait and the triple-buffer queue a normal
    // View pays - that queue is the trailing dot under the pen tip), classic
    // View overlay otherwise.
    private lateinit var inkOverlay: LocalInk
    private var inkFrontBuffer: InkFrontBuffer? = null
    private lateinit var prefs: SharedPreferences
    private lateinit var pairingIdentity: PairingIdentity
    private var connectionManager: ConnectionManager? = null
    private var reverseService: ReverseCaptureService? = null
    private var reverseServiceBound = false
    @Volatile private var videoDecoder: VideoDecoder? = null
    @Volatile private var surfaceActive = false
    private val decoderLock = Any()
    private var negotiatedCodec = Protocol.CODEC_AVC
    private var negotiatedWidth = 2456  // MatePad 11.5 native panel
    private var negotiatedHeight = 1600
    @Volatile private var activityResumed = false
    // True while the tablet is intentionally backgrounded for Tablet->PC
    // mirroring. The forward session must survive this backgrounding, so
    // surfaceDestroyed() skips its teardown when this is set.
    @Volatile private var mirrorActive = false
    private var syntheticCount = 0L
    // Manager teardown blocks up to join(1500) - never on the UI thread (ANR).
    private val teardownExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "scln-teardown").apply { isDaemon = true }
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray,
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode != CAMERA_PERMISSION_REQUEST) return
        permissionGranted = grantResults.firstOrNull() == android.content.pm.PackageManager.PERMISSION_GRANTED
        permissionLatch?.countDown()
    }

    // ---- Synchronization for ReverseCaptureService.Listener ----------------
    //
    // requestUserPrerequisites()/movePlacement() run on the service's
    // "scln-transition" background thread and must block it until the main
    // thread has an answer - a permission result, a consent result, or
    // onResume. runOnUiThread{} never blocks its caller, so posting the
    // Activity-only work there and awaiting a latch here cannot deadlock
    // against the UI thread, only time out if nobody ever answers.
    @Volatile private var foregroundLatch: CountDownLatch? = null
    @Volatile private var permissionLatch: CountDownLatch? = null
    @Volatile private var permissionGranted = false
    @Volatile private var projectionLatch: CountDownLatch? = null
    @Volatile private var projectionGranted = false
    // Set once, in onDestroy(), before it counts down every open latch so a
    // blocked wait fails fast instead of sitting out its full timeout.
    // CountDownLatch.await() returns true whenever the count reaches zero -
    // it cannot distinguish "the user answered" from "nobody ever will
    // again" on its own, so each awaitXxx() checks this flag explicitly
    // after the latch resolves, rather than trusting a bare true.
    @Volatile private var destroyed = false

    /**
     * Blocks the calling thread until the activity is resumed, or gives up.
     * Two phases: a short REORDER_TO_FRONT attempt first, since that alone is
     * enough in the overwhelmingly common case; then, only if that did not
     * land, the notification's "Continue" action fallback (spec Sec4) with a
     * much longer wait, since from here it depends on the user noticing and
     * tapping it rather than on Android itself.
     */
    private fun awaitForeground(): Boolean {
        if (activityResumed) return true
        val latch = CountDownLatch(1)
        foregroundLatch = latch
        runOnUiThread { bringActivityToForeground() }
        var arrived = try {
            latch.await(FOREGROUND_FIRST_ATTEMPT_MS, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt(); false
        }
        if (!arrived && activityResumed) arrived = true
        if (!arrived) {
            reverseService?.postContinueNotification()
            // Tell the PC this is a stuck-window wait, not work in progress -
            // that distinction is what arms its shell-level wake.
            reverseService?.noteStageAwaitingUserAction()
            arrived = try {
                latch.await(FOREGROUND_CONTINUE_WAIT_MS, TimeUnit.MILLISECONDS)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt(); false
            }
            if (!arrived && activityResumed) arrived = true
        }
        foregroundLatch = null
        if (destroyed) return false
        if (arrived) reverseService?.clearContinueNotification()
        return arrived
    }

    private fun awaitCameraPermission(): Boolean {
        val latch = CountDownLatch(1)
        permissionGranted = false
        permissionLatch = latch
        runOnUiThread { requestPermissions(arrayOf(android.Manifest.permission.CAMERA), CAMERA_PERMISSION_REQUEST) }
        try {
            latch.await(CAMERA_PERMISSION_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        permissionLatch = null
        return !destroyed && permissionGranted
    }

    private fun awaitFreshProjection(): Boolean {
        val latch = CountDownLatch(1)
        projectionGranted = false
        projectionLatch = latch
        // The consent dialog dies instantly (RESULT_CANCELED in ~300ms) when
        // launched from an activity that is not the focused window - which is
        // exactly the state during a camera-to-screen switch, where the app
        // sits behind the launcher and the PC's wake (adb am start) takes a
        // second to land. So the launch waits for focus first, up to five
        // seconds, and only then raises the dialog; past the deadline it
        // launches anyway as a best effort rather than failing unseen.
        fun tryLaunch(attempt: Int) {
            if (destroyed || isFinishing) {
                // A corpse must not launch: a destroyed activity's result
                // launcher throws, and before the guard existed that throw
                // evaporated the whole transition with it.
                latch.countDown()
                return
            }
            if (!window.decorView.hasWindowFocus() && attempt < 20) {
                window.decorView.postDelayed({ tryLaunch(attempt + 1) }, 250)
                return
            }
            FileLog.log("consent launch attempt=$attempt focused=${window.decorView.hasWindowFocus()}")
            try {
                val manager = getSystemService(MediaProjectionManager::class.java)
                capturePermissionLauncher.launch(manager.createScreenCaptureIntent())
            } catch (e: Exception) {
                FileLog.log("consent launch threw ${e.javaClass.simpleName}: ${e.message}")
                latch.countDown()
            }
        }
        runOnUiThread {
            FileLog.log("consent launch requested destroyed=$destroyed finishing=$isFinishing")
            tryLaunch(0)
        }
        try {
            latch.await(PROJECTION_CONSENT_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        projectionLatch = null
        return !destroyed && projectionGranted
    }

    private fun stageLabel(stage: Int): String = when (stage) {
        Protocol.MIRROR_STAGE_AWAITING_CONSENT -> "Waiting for screen-share permission..."
        Protocol.MIRROR_STAGE_AWAITING_PERMISSION -> "Waiting for camera permission..."
        Protocol.MIRROR_STAGE_MOVING_ACTIVITY -> "Switching..."
        Protocol.MIRROR_STAGE_OPENING_CAMERA -> "Opening camera..."
        Protocol.MIRROR_STAGE_STARTING_ENCODER -> "Starting..."
        Protocol.MIRROR_STAGE_AWAITING_USER_ACTION -> "Tap Continue in the notification..."
        else -> "Working..."
    }

    private val reverseServiceListener = object : ReverseCaptureService.Listener {
        override fun onCaptureState(active: Boolean, detail: String) {
            // Track mirror state first: surfaceDestroyed() consults this to
            // decide whether the forward session may be torn down while the
            // activity is intentionally backgrounded for mirroring.
            mirrorActive = active
            if (!active && detail != "Mirror off") {
                prefs.edit().putBoolean("mirror_to_pc", false).apply()
            }
            if (!active) {
                // Not every arrival here answers a specific PC revision - an
                // unplanned capture death (consent revoked, the camera taken
                // by another app, an unrecoverable encoder failure) reaches
                // this exactly the same way a planned stop does. The service
                // has already reset appliedMode (and, in stopCapture's own
                // else-branch, appliedProfile too) to Forward by the time
                // this runs - both startFor's onStopped callback and
                // stopCapture's own else-branch do this before notifying -
                // so this simply reports it. A planned stop also
                // reports through onModeApplied and so sends this a second,
                // harmless time - re-sending an unchanged state is a no-op
                // (spec Sec3).
                val service = reverseService
                connectionManager?.sendMirrorStatus(
                    revision = service?.currentRevision ?: 0,
                    mode = service?.appliedMode ?: Protocol.MIRROR_MODE_FORWARD,
                    profile = service?.appliedProfile ?: Protocol.MIRROR_PROFILE_SMOOTH,
                    result = Protocol.MIRROR_RESULT_STOPPED,
                    reason = Protocol.MIRROR_REASON_NONE,
                    unsolicited = true,
                )
            }
            // Placement is no longer decided here: ReverseCaptureService.
            // applyPlan already moved the activity to wherever the target
            // mode's ModeRequirements says it belongs (Sec2), before ever
            // starting or stopping capture. The old blanket "reverse means
            // background" here predates mode-aware placement and was wrong
            // for a camera target, which needs the foreground.
            updateMirrorUi(active, detail)
        }

        override fun onModeApplied(revision: Int, mode: Int, profile: Int, result: Int, reason: Int, unsolicited: Boolean) {
            val service = reverseService
            connectionManager?.sendMirrorStatus(
                revision, mode, profile,
                service?.appliedWidth ?: 0, service?.appliedHeight ?: 0,
                service?.appliedFps ?: 0, (service?.appliedRotation ?: 0) / 90,
                result, reason, unsolicited,
            )
        }

        override fun onModeProgress(revision: Int, stage: Int, unsolicited: Boolean) {
            val service = reverseService
            connectionManager?.sendMirrorStatus(
                revision, service?.appliedMode ?: Protocol.MIRROR_MODE_FORWARD,
                service?.appliedProfile ?: Protocol.MIRROR_PROFILE_SMOOTH,
                0, 0, 0, 0, Protocol.MIRROR_RESULT_IN_PROGRESS, stage, unsolicited,
            )
            updateMirrorUi(false, stageLabel(stage))
        }

        override fun requestUserPrerequisites(mode: Int): Boolean {
            // Spec Sec4: bring the activity forward before asking for
            // anything, regardless of where [mode] will finally want to be -
            // the reverse order raises a dialog behind a backgrounded app.
            if (!awaitForeground()) return false
            val req = requirementsFor(mode)
            if (req.needsCameraPermission &&
                checkSelfPermission(android.Manifest.permission.CAMERA) !=
                    android.content.pm.PackageManager.PERMISSION_GRANTED
            ) {
                if (!awaitCameraPermission()) return false
            }
            if (req.needsProjectionConsent && !awaitFreshProjection()) return false
            return true
        }

        override fun movePlacement(placement: Placement): Boolean = when (placement) {
            Placement.BACKGROUND -> {
                runOnUiThread { if (activityResumed) moveTaskToBack(true) }
                true
            }
            Placement.FOREGROUND -> awaitForeground()
        }
    }

    private val reverseServiceConnection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, binder: IBinder?) {
            reverseService = (binder as? ReverseCaptureService.LocalBinder)?.service
            reverseServiceBound = reverseService != null
            reverseService?.setListener(reverseServiceListener)
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            reverseServiceBound = false
            reverseService = null
            updateMirrorUi(false, "Capture service disconnected")
        }
    }

    private val capturePermissionLauncher = registerForActivityResult(
        ActivityResultContracts.StartActivityForResult(),
    ) { result ->
        val data = result.data
        FileLog.log("consent result code=${result.resultCode} hasData=${data != null}")
        if (result.resultCode != Activity.RESULT_OK || data == null) {
            projectionGranted = false
        } else {
            // Hand the service the consent token, NOT a projection built from
            // it. Android 14 refuses getMediaProjection() unless a foreground
            // service of type mediaProjection is already running, and it
            // refuses by throwing SecurityException from the activity-result
            // callback - which killed the app outright rather than failing the
            // start. The service is the only thing that knows when it is
            // foreground, so it is the only thing that can safely make the call.
            projectionGranted = reverseService?.acceptProjectionConsent(result.resultCode, data) == true
        }
        projectionLatch?.countDown()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = getSharedPreferences("superclone", MODE_PRIVATE)
        pairingIdentity = PairingIdentity(prefs)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val root = FrameLayout(this).apply { setBackgroundColor(Color.BLACK) }
        surfaceView = SurfaceView(this)
        root.addView(surfaceView, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))

        // Local pen feedback sits ON TOP of the video: the stroke appears the
        // instant the pen moves, while the real ink arrives a round trip later.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val inkSurface = SurfaceView(this).apply {
                setZOrderOnTop(true)
                holder.setFormat(PixelFormat.TRANSLUCENT)
            }
            root.addView(inkSurface, FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
            val fb = InkFrontBuffer(inkSurface)
            if (fb.isValid) {
                inkOverlay = fb
                inkFrontBuffer = fb
                Log.i("SuperClone", "Local ink via front-buffered rendering")
            } else {
                root.removeView(inkSurface)
                inkOverlay = InkOverlay(this)
                root.addView(inkOverlay as InkOverlay, FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
                Log.i("SuperClone", "Front buffer unsupported - classic ink overlay")
            }
        } else {
            inkOverlay = InkOverlay(this)
            root.addView(inkOverlay as InkOverlay, FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        }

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
        addDisplaySelector(root)

        setContentView(root)
        bindService(
            Intent(this, ReverseCaptureService::class.java),
            reverseServiceConnection,
            Context.BIND_AUTO_CREATE,
        )
        // Started, not only bound: a bound-only service dies with its last
        // binding, and this device freezes cached processes whole - which cut
        // the PC off the moment the activity hid. The keepalive foreground
        // (connected-device type) keeps the reconnect thread schedulable.
        startService(
            Intent(this, ReverseCaptureService::class.java)
                .setAction(ReverseCaptureService.ACTION_KEEPALIVE))
        enterImmersiveMode()
        requestHighestRefreshRate()
        surfaceView.holder.addCallback(this)
        updateStatus("Waiting for surface...", visible = true)
    }

    /**
     * The MatePad panel is 120Hz but HarmonyOS may park the window at 60Hz,
     * which alone adds ~8ms of average display phase to every frame.
     */
    @Suppress("DEPRECATION")
    private fun requestHighestRefreshRate() {
        try {
            val display = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) display else windowManager.defaultDisplay
            val modes = display?.supportedModes ?: return
            val current = display.mode
            val best = modes
                .filter { it.physicalWidth == current.physicalWidth && it.physicalHeight == current.physicalHeight }
                .maxByOrNull { it.refreshRate } ?: return
            window.attributes = window.attributes.apply { preferredDisplayModeId = best.modeId }
            Log.d("SuperClone", "Requested display mode ${best.physicalWidth}x${best.physicalHeight}@${best.refreshRate}")
        } catch (e: Exception) {
            Log.w("SuperClone", "Could not request refresh rate: ${e.message}")
        }
    }

    @Suppress("DEPRECATION")
    private fun enterImmersiveMode() {
        // systemUiVisibility is a no-op on Android 12+, which left the window
        // inset by the system bars - the black frame Omar saw around a picture
        // whose aspect already matched the panel exactly.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let {
                it.hide(android.view.WindowInsets.Type.systemBars())
                it.systemBarsBehavior =
                    android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    or View.SYSTEM_UI_FLAG_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_LAYOUT_STABLE)
        }
        // Draw into the cutout area too - otherwise the panel is short by the
        // notch strip and the video is letterboxed against it.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
    }

    /**
     * Ask the display for a rate, because right now nobody asks.
     *
     * dumpsys SurfaceFlinger showed "Frame Rate Overrides (setFrameRate): {}" -
     * completely empty - so no layer on this device votes at all and the panel
     * falls back to whatever Huawei's frame-rate manager picks, which is 60.
     * The panel does support 90 and 120 and does switch modes live, and this
     * app has been observed at 90, so the ceiling is not fixed. A vote costs
     * nothing and is the only documented way an app expresses the rate it wants.
     */
    private fun voteForHighRefreshRate(holder: SurfaceHolder) {
        Log.i("SuperClone_Rate", "vote entry: api=${Build.VERSION.SDK_INT}")
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return
        try {
            val surface = holder.surface
            if (surface == null || !surface.isValid) {
                Log.i("SuperClone_Rate", "no valid surface yet (null=${surface == null})")
                return
            }
            // The panel's fastest mode. CHANGE_FRAME_RATE_ALWAYS says a visible
            // mode switch is acceptable - we would rather have the rate.
            surface.setFrameRate(
                120f,
                Surface.FRAME_RATE_COMPATIBILITY_DEFAULT,
                Surface.CHANGE_FRAME_RATE_ALWAYS,
            )
            Log.i("SuperClone_Rate", "setFrameRate(120) called on the video surface, api=${Build.VERSION.SDK_INT}")
        } catch (e: Throwable) {
            Log.i("SuperClone_Rate", "setFrameRate refused: ${e::class.java.simpleName}: ${e.message}")
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        voteForHighRefreshRate(holder)
        surfaceActive = true
        // If the connection survived a mirror-induced backgrounding
        // (mirrorActive kept surfaceDestroyed() from tearing it down), reuse
        // it - do NOT spin up a second session. A fresh decoder is created
        // lazily in onVideoFrame against this new surface, and mirrorActive is
        // cleared by the onCaptureState(false) that brought us back to front.
        if (connectionManager != null) return
        val manager = ConnectionManager(
            transportsProvider = {
                val transports = mutableListOf<Transport>(UsbAdbTransport())
                prefs.getString("wifi_host", null)?.takeIf { it.isNotBlank() }?.let {
                    transports.add(WifiTransport(it))
                }
                transports
            },
            requestWidth = 2456, requestHeight = 1600, requestFps = 60,
            pairingIdentity = pairingIdentity,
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

                override fun onConnected(transportName: String, width: Int, height: Int, fps: Int, codec: Int) {
                    negotiatedCodec = codec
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
                    // ProtocolSession invokes this on its ordered decoder
                    // worker, never its socket reader. decodeFrame stays INSIDE
                    // the lock: concurrent codec release is a native UAF on
                    // several vendor HALs (Huawei included).
                    if (!surfaceActive) return
                    synchronized(decoderLock) {
                        if (!surfaceActive) return
                        val decoder = videoDecoder ?: VideoDecoder(
                            surfaceView.holder.surface, negotiatedWidth, negotiatedHeight,
                            negotiatedCodec) { width, height ->
                                negotiatedWidth = width
                                negotiatedHeight = height
                                runOnUiThread { applyAspectRatio(width, height) }
                            }
                            .also { it.start(); videoDecoder = it }
                        decoder.decodeFrame(payload, flags and Protocol.FLAG_VIDEO_CONFIG != 0)
                    }
                }

                override fun onMirrorRequest(revision: Int, mode: Int, profile: Int) {
                    // One entry point. The service decides what the change
                    // means and serializes it on its own transition executor;
                    // this only forwards - see ReverseCaptureService.applyPlan
                    // for the state machine this used to hold inline.
                    //
                    // The singleton fallback matters on this tablet: the
                    // system destroys the backgrounded activity while this
                    // ConnectionManager (owned by the destroyed instance)
                    // keeps the session alive - and onDestroy nulled the
                    // binder reference, so requests bounced as "activity
                    // unavailable" while the service ran on regardless.
                    (reverseService ?: ReverseCaptureService.instance)
                        ?.requestMode(revision, mode, profile)
                        ?: connectionManager?.sendMirrorStatus(
                            revision, Protocol.MIRROR_MODE_FORWARD,
                            profile, 0, 0, 0, 0,
                            Protocol.MIRROR_RESULT_STOPPED,
                            Protocol.MIRROR_REASON_ACTIVITY_UNAVAILABLE, false)
                }
            })
        connectionManager = manager
        manager.start()
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {}

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        surfaceActive = false
        if (mirrorActive) {
            // Intentionally backgrounded for Tablet->PC mirroring: keep the
            // forward session alive (heartbeat, MSG_MIRROR_STATUS, control,
            // pen input). The PC pauses forward video during mirror mode, so
            // there is nothing to render - just stop the decoder and let the
            // surface go. surfaceCreated() re-initializes the decoder with a
            // fresh surface when we come back to the front, without re-creating
            // the connection.
            stopDecoder()
            return
        }
        val manager = connectionManager
        connectionManager = null
        teardownExecutor.execute { manager?.stop() }
        // Decoder teardown stays synchronous: the surface is invalid once we
        // return, and the lock guarantees no decode is in flight afterwards.
        stopDecoder()
    }

    override fun onResume() {
        super.onResume()
        activityResumed = true
        // Wakes whichever of awaitForeground()'s two phases is currently
        // waiting - the initial REORDER_TO_FRONT attempt, or the longer wait
        // after the notification's "Continue" action was posted.
        foregroundLatch?.countDown()
        reverseService?.clearContinueNotification()
    }

    override fun onPause() {
        activityResumed = false
        super.onPause()
    }

    /** Bring this activity to the front so the mandatory consent dialog can show. */
    private fun bringActivityToForeground() {
        if (activityResumed) return
        try {
            val intent = Intent(this, MainActivity::class.java).apply {
                flags = Intent.FLAG_ACTIVITY_REORDER_TO_FRONT or Intent.FLAG_ACTIVITY_NEW_TASK
            }
            startActivity(intent)
        } catch (_: Exception) {
            Log.w("SuperClone", "Could not bring activity to foreground")
        }
    }

    override fun onDestroy() {
        if (isFinishing) {
            reverseService?.stopCapture(Protocol.REV_STOP_ACTIVITY, "Tablet client closed")
        }
        // Nothing will ever answer these callbacks again - wake whichever of
        // requestUserPrerequisites()/movePlacement() is blocked waiting on
        // this activity so it fails fast rather than sitting out its full
        // (up to two-minute) timeout for no reason. `destroyed` must be set
        // before counting down: CountDownLatch.await() returning true only
        // means the count reached zero, not that anyone answered, and each
        // awaitXxx() consults this flag to tell the two apart.
        destroyed = true
        foregroundLatch?.countDown()
        permissionLatch?.countDown()
        projectionLatch?.countDown()
        reverseService?.let { svc ->
            // Only clear if the listener is still OURS - the replacement
            // activity registered its own before this corpse got here.
            svc.clearListener(reverseServiceListener)
        }
        if (reverseServiceBound) {
            try { unbindService(reverseServiceConnection) } catch (_: Exception) {}
        }
        reverseServiceBound = false
        reverseService = null
        overlayHandler.removeCallbacks(hideDisplayMenu)
        inkFrontBuffer?.release()
        teardownExecutor.shutdown()
        super.onDestroy()
    }

    private fun stopDecoder() {
        // Signal first so a lossless input-buffer retry can leave before this
        // thread waits on the Huawei HAL safety lock.
        videoDecoder?.requestStop()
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

    private val surfaceLocation = IntArray(2)
    private val windowLocation = IntArray(2)
    private var pressureScale = 1f
    // Palm rejection: once the M-Pencil has been seen, finger contacts are
    // ignored so a resting hand cannot draw. Cleared when the pen leaves
    // proximity for a while, so the tablet is still usable by touch alone.
    private var lastStylusAtMs = 0L
    private val stylusGraceMs = 1500L
    private val stylusActive: Boolean
        get() = android.os.SystemClock.elapsedRealtime() - lastStylusAtMs < stylusGraceMs

    /**
     * M-Pencil (and most styluses) report pressure in a device range whose max
     * is below 1.0; raw forwarding made Fresco feel numb. Normalize to the
     * device's actual range, then a gamma lift so light strokes respond.
     */
    // The wire pressure curve, and therefore what Fresco actually receives. The
    // local preview is fed the SAME value, so what Omar sees is what the brush
    // gets - tuning this tunes both together.
    //
    // gamma < 1 lifts light touches: at 0.7 a 0.2 press arrives as 0.32, at 0.5
    // it arrives as 0.45. Lower = more sensitive at the light end, which is the
    // end you feel. Live-tunable so this can be dialled in by drawing rather
    // than by rebuilding:
    //   adb shell settings put global superclone_pressure_gamma 0.55
    private var pressureGamma = 1.0f
    private var rawMin = 1f
    private var rawMax = 0f
    private var pressureSamples = 0

    private fun mapPressure(raw: Float): Float {
        val normalized = (raw * pressureScale).coerceIn(0f, 1f)
        // Report the range actually being produced, so tuning is informed by
        // this pen on this glass rather than by assumption.
        if (normalized > 0f) {
            if (normalized < rawMin) rawMin = normalized
            if (normalized > rawMax) rawMax = normalized
            if (++pressureSamples >= 600) {
                Log.i("SuperClone_Pressure",
                      "raw span ${"%.3f".format(rawMin)}..${"%.3f".format(rawMax)}" +
                      "  gamma $pressureGamma" +
                      "  -> wire ${"%.3f".format(Math.pow(rawMin.toDouble(), pressureGamma.toDouble()))}" +
                      "..${"%.3f".format(Math.pow(rawMax.toDouble(), pressureGamma.toDouble()))}")
                pressureSamples = 0; rawMin = 1f; rawMax = 0f
            }
        }
        if (pressureGamma == 1.0f) return normalized
        return Math.pow(normalized.toDouble(), pressureGamma.toDouble()).toFloat()
    }

    /**
     * Pen modifier bits for the wire: barrel button and eraser end. They ride
     * in the high nibble of the pointerId byte, so the payload size is unchanged.
     */
    private fun penBits(ev: MotionEvent, idx: Int): Int {
        var bits = 0
        if (ev.buttonState and MotionEvent.BUTTON_STYLUS_PRIMARY != 0) bits = bits or 0x10
        if (ev.getToolType(idx) == MotionEvent.TOOL_TYPE_ERASER) bits = bits or 0x20
        return bits
    }

    /** Index of the first stylus pointer in this event, or -1. */
    private fun stylusIndex(ev: MotionEvent): Int {
        for (i in 0 until ev.pointerCount) {
            val t = ev.getToolType(i)
            if (t == MotionEvent.TOOL_TYPE_STYLUS || t == MotionEvent.TOOL_TYPE_ERASER) return i
        }
        return -1
    }

    private data class SurfaceMapping(
        val originX: Float,
        val originY: Float,
        val width: Float,
        val height: Float,
    )

    private fun currentSurfaceMapping(): SurfaceMapping {
        surfaceView.getLocationInWindow(surfaceLocation)
        window.decorView.getLocationInWindow(windowLocation)
        val originX = (surfaceLocation[0] - windowLocation[0]).toFloat()
        val originY = (surfaceLocation[1] - windowLocation[1]).toFloat()
        val w = surfaceView.width.coerceAtLeast(1).toFloat()
        val h = surfaceView.height.coerceAtLeast(1).toFloat()
        return SurfaceMapping(originX, originY, w, h)
    }

    /** Maps a window point to one normalized protocol sample. */
    private fun mapPoint(
        mapping: SurfaceMapping,
        action: Int,
        pointerId: Int,
        wx: Float,
        wy: Float,
        pressure: Float,
    ): InputSample {
        val nx = ((wx - mapping.originX) / mapping.width).coerceIn(0f, 1f)
        val ny = ((wy - mapping.originY) / mapping.height).coerceIn(0f, 1f)
        return InputSample(action, pointerId, nx, ny, pressure)
    }

    /** Pen proximity: moves the Windows brush cursor without drawing. */
    override fun onGenericMotionEvent(event: MotionEvent?): Boolean {
        event?.let { ev ->
            val si = stylusIndex(ev)
            if (si < 0) return super.onGenericMotionEvent(ev)
            lastStylusAtMs = android.os.SystemClock.elapsedRealtime()
            val penMods = penBits(ev, si)
            val pointerId = (ev.getPointerId(si) and 0x0F) or penMods
            val mapping = currentSurfaceMapping()
            when (ev.actionMasked) {
                MotionEvent.ACTION_HOVER_ENTER, MotionEvent.ACTION_HOVER_MOVE -> {
                    inkOverlay.onHover(ev.getX(si), ev.getY(si))
                    val samples = ArrayList<InputSample>(ev.historySize + 1)
                    for (i in 0 until ev.historySize) {
                        samples.add(mapPoint(mapping, 4 /*HOVER*/, pointerId,
                            ev.getHistoricalX(si, i), ev.getHistoricalY(si, i), 0f))
                    }
                    samples.add(mapPoint(mapping, 4 /*HOVER*/, pointerId,
                        ev.getX(si), ev.getY(si), 0f))
                    connectionManager?.sendInputBatch(samples)
                }
                MotionEvent.ACTION_HOVER_EXIT -> inkOverlay.onHoverExit().also { connectionManager?.sendInputBatch(listOf(
                    mapPoint(mapping, 5 /*HOVER_EXIT*/, pointerId,
                        ev.getX(si), ev.getY(si), 0f))) }
            }
            return true
        }
        return super.onGenericMotionEvent(event)
    }

    @SuppressLint("ClickableViewAccessibility")
    private var uiTouchNs = 0L
    private var uiTouchCount = 0
    private var downLogCount = 0

    override fun onTouchEvent(event: MotionEvent?): Boolean {
        val tTouch0 = System.nanoTime()
        event?.let { ev ->
            val si = stylusIndex(ev)
            if (si >= 0) lastStylusAtMs = android.os.SystemClock.elapsedRealtime()

            // Palm rejection: with the pen in play, finger contacts are the
            // hand resting on the glass - never the intended input.
            if (si < 0 && stylusActive) return true
            val penMods = if (si >= 0) penBits(ev, si) else 0
            val idx = if (si >= 0) si else 0

            if (ev.actionMasked == MotionEvent.ACTION_DOWN) {
                // Full-rate delivery: without this Android batches touch samples
                // to vsync and a fast pen stroke arrives chunky and late.
                surfaceView.requestUnbufferedDispatch(ev)
                pressureGamma = runCatching {
                    android.provider.Settings.Global.getFloat(
                        contentResolver, "superclone_pressure_gamma", 1.0f)
                }.getOrDefault(1.0f)
                val range = ev.device?.getMotionRange(MotionEvent.AXIS_PRESSURE, ev.source)
                pressureScale = if (range != null && range.max > 0.05f) 1f / range.max else 1f
                // Pressure diagnosis: raw vs mapped vs device range. If raw
                // varies across strokes but Fresco shows no weight change,
                // the wire is fine and the loss is downstream of us; if raw
                // is flat at the source, the digitizer path changed.
                if (++downLogCount % 20 == 0) {
                    Log.i("SuperClone_Pen",
                        "DOWN #$downLogCount raw=${ev.getPressure(idx)} " +
                        "mapped=${mapPressure(ev.getPressure(idx))} " +
                        "scale=$pressureScale rangeMax=${range?.max}")
                }
            }

            val pointerId = (ev.getPointerId(idx) and 0x0F) or penMods
            val mapping = currentSurfaceMapping()
            // Preserve every historical sample, but serialize this entire
            // MotionEvent once so stale coordinates cannot become a burst of
            // separate TCP writes ahead of the current pen position.
            val samples = ArrayList<InputSample>(ev.historySize + 1)
            if (ev.actionMasked == MotionEvent.ACTION_MOVE) {
                for (i in 0 until ev.historySize) {
                    samples.add(mapPoint(mapping, 2, pointerId,
                        ev.getHistoricalX(idx, i), ev.getHistoricalY(idx, i),
                        mapPressure(ev.getHistoricalPressure(idx, i))))
                }
            }
            samples.add(mapPoint(mapping, ev.actionMasked, pointerId,
                ev.getX(idx), ev.getY(idx), mapPressure(ev.getPressure(idx))))
            connectionManager?.sendInputBatch(samples)

            // Draw the stroke locally, right now, before any of it leaves the
            // tablet. This is the whole reason the overlay exists: the ink that
            // comes back from Fresco is a full round trip behind the pen, and
            // without a local line under the tip that trip is all you feel.
            // Draw exactly what we send, no more and no less. Gating this on a
            // confirmed TOOL_TYPE_STYLUS while the send path used any pointer
            // meant that whenever the pen reported itself as a plain touch -
            // which this digitizer does intermittently - the stroke reached
            // Fresco but no local line appeared. That is the "sometimes yes,
            // sometimes no" Omar saw. Palm rejection above already decided what
            // counts as input; this must not second-guess it.
            run {
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN ->
                        inkOverlay.onDown(ev.getX(idx), ev.getY(idx),
                                          mapPressure(ev.getPressure(idx)))
                    MotionEvent.ACTION_MOVE -> {
                        for (i in 0 until ev.historySize) {
                            inkOverlay.onMove(ev.getHistoricalX(idx, i),
                                              ev.getHistoricalY(idx, i),
                                              mapPressure(ev.getHistoricalPressure(idx, i)))
                        }
                        inkOverlay.onMove(ev.getX(idx), ev.getY(idx),
                                          mapPressure(ev.getPressure(idx)))
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL ->
                        inkOverlay.onUp(ev.getX(idx), ev.getY(idx),
                                        mapPressure(ev.getPressure(idx)))
                }
            }
        }
        // The UI thread is where the instant line lives. If anything here
        // blocks - the send queue, the overlay - the local ink freezes exactly
        // when the pen is moving fastest, which is when it matters most.
        uiTouchNs += System.nanoTime() - tTouch0
        if (++uiTouchCount >= 240) {
            android.util.Log.i("SuperClone_UI",
                "touch handler ${uiTouchNs / uiTouchCount / 1000}us avg over $uiTouchCount events")
            uiTouchNs = 0; uiTouchCount = 0
        }
        return super.onTouchEvent(event)
    }

    private fun updateStatus(message: String, visible: Boolean) {
        runOnUiThread {
            statusText.text = message
            statusText.visibility = if (visible) View.VISIBLE else View.GONE
        }
    }

    private fun addDisplaySelector(root: FrameLayout) {
        val labels = arrayOf("Drawing", "Screen 1", "Screen 2")
        val selected = prefs.getInt("display_target", 0).coerceIn(0, 2)
        val selector = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.END
            elevation = dp(16).toFloat()
        }

        displayButton = selectorText("${labels[selected]}  ▾", compact = true).apply {
            contentDescription = "Choose display"
            setOnClickListener {
                val opening = displayMenu.visibility != View.VISIBLE
                displayMenu.visibility = if (opening) View.VISIBLE else View.GONE
                overlayHandler.removeCallbacks(hideDisplayMenu)
                if (opening) overlayHandler.postDelayed(hideDisplayMenu, 4_000)
            }
        }
        selector.addView(displayButton)

        displayMenu = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
            setPadding(dp(6), dp(6), dp(6), dp(6))
            background = roundedBackground(Color.argb(220, 16, 18, 22), 12f)
        }
        labels.forEachIndexed { target, label ->
            val option = selectorText(label, compact = false).apply {
                setOnClickListener {
                    prefs.edit().putInt("display_target", target).apply()
                    displayButton.text = "$label  ▾"
                    connectionManager?.sendDisplaySelection(target)
                    overlayHandler.removeCallbacks(hideDisplayMenu)
                    displayMenu.visibility = View.GONE
                }
            }
            displayMenu.addView(option, LinearLayout.LayoutParams(dp(150), dp(48)))
        }
        selector.addView(displayMenu)

        mirrorButton = selectorText("Mirror to PC  OFF", compact = true).apply {
            contentDescription = "Mirror tablet screen to PC"
            setOnClickListener { toggleMirrorToPc() }
        }
        selector.addView(
            mirrorButton,
            LinearLayout.LayoutParams(dp(150), dp(44)).apply { topMargin = dp(8) },
        )

        val layout = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.END,
        ).apply { setMargins(0, dp(24), dp(24), 0) }
        root.addView(selector, layout)
    }

    /**
     * The on-screen toggle and a PC request are two views of the same state,
     * and both now drive it through the identical path: requestMode() on the
     * service's serialized executor. This used to call startCapture()/
     * stopCapture() directly on the UI thread - a second, unserialized entry
     * point into exactly the resource this whole redesign exists to
     * serialize, and a tap here while a PC-driven transition was executing
     * could have raced it.
     *
     * There is no PC revision to answer, so this reuses the tablet's own
     * last-known revision (spec Sec1: revisions belong to the PC) and marks
     * the result unsolicited, which is accepted unconditionally on the wire
     * rather than compared against a pending revision (spec Sec6).
     */
    private fun toggleMirrorToPc() {
        val service = reverseService ?: return
        val targetMode = if (service.appliedMode != Protocol.MIRROR_MODE_FORWARD) {
            Protocol.MIRROR_MODE_FORWARD
        } else {
            Protocol.MIRROR_MODE_REVERSE_SCREEN
        }
        service.requestMode(service.currentRevision, targetMode, service.appliedProfile, unsolicited = true)
    }

    private fun updateMirrorUi(active: Boolean, detail: String) {
        runOnUiThread {
            if (!::mirrorButton.isInitialized) return@runOnUiThread
            mirrorButton.text = when {
                active -> "Mirror to PC  ON"
                detail.contains("Starting", ignoreCase = true) -> "Mirror to PC  ..."
                detail.contains("permission", ignoreCase = true) -> "Mirror to PC  ..."
                else -> "Mirror to PC  OFF"
            }
            mirrorButton.background = roundedBackground(
                if (active) Color.argb(225, 24, 112, 76) else Color.argb(205, 28, 31, 37),
                10f,
            )
            mirrorButton.contentDescription = "Mirror tablet screen to PC. $detail"
        }
    }

    private fun selectorText(label: String, compact: Boolean) = TextView(this).apply {
        text = label
        setTextColor(Color.WHITE)
        textSize = if (compact) 14f else 16f
        gravity = Gravity.CENTER
        setPadding(dp(14), 0, dp(14), 0)
        minHeight = dp(44)
        background = roundedBackground(Color.argb(205, 28, 31, 37), 10f)
        isClickable = true
        isFocusable = true
    }

    private fun roundedBackground(color: Int, radiusDp: Float) = GradientDrawable().apply {
        setColor(color)
        cornerRadius = dp(radiusDp.toInt()).toFloat()
    }

    private fun dp(value: Int): Int =
        (value * resources.displayMetrics.density + 0.5f).toInt()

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

    companion object {
        private const val CAMERA_PERMISSION_REQUEST = 4711

        // How long awaitForeground() waits on each of its two phases. The
        // first is a plain REORDER_TO_FRONT attempt, which normally lands in
        // well under a second; the second only runs once the notification's
        // "Continue" action has been posted, so it has to allow for a human
        // actually noticing and tapping it, not just Android processing an
        // intent. Neither number comes from the spec, which states the
        // requirement (bounded, not indefinite) without naming one - chosen
        // to be generous enough that a real device is never cut off
        // mid-permission-dialog, while still resolving a genuinely stuck
        // transition in well under the PC's own patience for a "reconnecting"
        // mirror.
        private const val FOREGROUND_FIRST_ATTEMPT_MS = 4_000L
        private const val FOREGROUND_CONTINUE_WAIT_MS = 55_000L

        // Camera permission is one dialog tap; MediaProjection consent is the
        // same, but people read it before tapping Allow more often than a
        // camera prompt, and Sec3 explicitly expects it can stay open "for a
        // minute" without the tablet giving up - hence the wider bound.
        private const val CAMERA_PERMISSION_TIMEOUT_MS = 60_000L
        private const val PROJECTION_CONSENT_TIMEOUT_MS = 120_000L
    }
}
