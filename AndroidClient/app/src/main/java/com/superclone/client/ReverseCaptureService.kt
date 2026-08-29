package com.superclone.client

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Binder
import android.os.Build
import android.os.IBinder
import android.util.Log
import androidx.core.app.NotificationCompat
import com.superclone.client.connection.ReverseConnectionManager
import com.superclone.client.protocol.PairingIdentity
import com.superclone.client.protocol.Protocol
import com.superclone.client.transport.Transport
import com.superclone.client.transport.UsbAdbTransport
import com.superclone.client.transport.WifiTransport
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit

/**
 * Owns the target-34 mediaProjection foreground lifetime, the reverse video
 * socket, and (this task) the serialized executor that turns a desired
 * `(mode, profile)` into whatever the tablet actually has to do to get
 * there - see docs/superpowers/specs/2026-08-28-reverse-mode-state-design.md
 * Sec4, which this class implements step for step.
 */
class ReverseCaptureService : Service() {
    interface Listener {
        fun onCaptureState(active: Boolean, detail: String)

        /**
         * The transition settled. `result` and `reason` follow the protocol.
         * `mode`/`profile` are what is ACTUALLY running now - on a rollback
         * that is the mode restored, never the one that was attempted; on a
         * full stop it is Forward. The PC trusts this field unconditionally
         * to paint its dashboard (spec Sec1 "desired vs applied"), so this is
         * the one value in this whole file that must never be a guess.
         *
         * `unsolicited` marks a status that is not a reply to a specific PC
         * revision - the on-tablet toggle, or the capture dying on its own -
         * so the sender can set wire byte 14 bit 0 correctly (spec Sec3/Sec6).
         */
        fun onModeApplied(revision: Int, mode: Int, profile: Int, result: Int, reason: Int, unsolicited: Boolean)

        /**
         * Still working. Repeated roughly every two seconds while a
         * transition runs, so the PC's 8s silence timeout (spec Sec6) measures
         * silence rather than slowness - a consent dialog left open for a
         * minute and a camera that is slow to open on a hot device are both
         * covered by the same repeating pulse, with no special case for
         * either. `stage` is one of Protocol.MIRROR_STAGE_*.
         */
        fun onModeProgress(revision: Int, stage: Int, unsolicited: Boolean)

        /**
         * Brings the activity to the foreground and satisfies whatever
         * [mode] requires the user to answer - camera permission and/or
         * fresh MediaProjection consent - blocking the calling thread (the
         * transition executor, never the UI thread) until the answer is in.
         *
         * Spec Sec4: anything the user must answer happens with the activity
         * already in front, and only then does placement move to wherever
         * the target mode finally needs it - so this always brings the
         * activity forward first, regardless of what [mode] ultimately wants.
         *
         * A freshly granted MediaProjection is handed back via
         * [pendingFreshProjection] rather than a return value: acquiring one
         * is the one sub-case a plain "was the user satisfied" boolean
         * cannot carry, and not every call produces one.
         *
         * Returns false if nothing is bound to answer, or the user refuses.
         */
        fun requestUserPrerequisites(mode: Int): Boolean

        /**
         * Moves the app to [placement] and confirms it arrived. FOREGROUND is
         * confirmed by the activity's own `onResume`, never assumed (spec
         * Sec4: a background-activity-start can be silently refused, and
         * continuing past that would go on to open a camera the system will
         * simply deny). BACKGROUND has no equivalent signal and is treated as
         * effective once requested, matching `moveTaskToBack` itself.
         */
        fun movePlacement(placement: Placement): Boolean
    }

    inner class LocalBinder : Binder() {
        val service: ReverseCaptureService get() = this@ReverseCaptureService
    }

    private val tag = "SuperClone_RevService"
    private val binder = LocalBinder()
    private var listener: Listener? = null
    // Mutated from both the transition executor thread and the main thread
    // (onDestroy, the ReverseConnectionManager.Listener callbacks below, and
    // ReverseCapture's own posted onStopped closure all touch these) -
    // @Volatile so a write on one thread is visible to a read on the other,
    // not just eventually consistent.
    @Volatile private var capture: ReverseCapture? = null
    @Volatile private var connectionManager: ReverseConnectionManager? = null
    @Volatile private var foreground = false

    // Every ReverseCapture this service builds captures its own generation
    // number at construction. Capture.stop() notifies asynchronously (posted
    // to the main looper - see ReverseCapture.stop's doc), so when startFor()
    // replaces a live capture with a fresh one, the OLD object's eventual
    // notification must not be allowed to clobber state the NEW object
    // already owns. Bumping this before tearing the old one down closes that
    // window: by the time any notification from the old generation runs, the
    // comparison below has already moved on.
    @Volatile private var captureGeneration = 0

    val isCapturing: Boolean get() = capture?.isRunning == true

    /** What is actually running, right now - never what was last attempted.
     *  Updated in exactly one place: [report], at the moment a transition
     *  (or an unplanned capture death) commits to a new truth. */
    @Volatile var appliedMode: Int = Protocol.MIRROR_MODE_FORWARD; private set
    @Volatile var appliedProfile: Int = Protocol.MIRROR_PROFILE_SMOOTH; private set
    val appliedWidth: Int get() = capture?.appliedWidth ?: 0
    val appliedHeight: Int get() = capture?.appliedHeight ?: 0
    val appliedFps: Int get() = capture?.appliedFps ?: 0
    val appliedRotation: Int get() = capture?.appliedRotation ?: 0

    /**
     * Set by a Listener's requestUserPrerequisites() implementation right
     * before it returns true for a mode that needed fresh MediaProjection
     * consent; consumed (read-and-cleared) by [startFor]. Public because the
     * grant is obtained on the Activity side, which already holds a
     * reference to this service through the normal bind - no extra plumbing
     * earns its keep here.
     */
    @Volatile var pendingFreshProjection: MediaProjection? = null

    /**
     * Turns a consent result into a MediaProjection, from inside the service.
     *
     * This has to happen here rather than in the activity's result callback.
     * Android 14 requires a foreground service of type mediaProjection to
     * already be running before getMediaProjection() is called, and enforces it
     * by throwing SecurityException - which, raised from an activity-result
     * callback, is not a failed start but a dead process. The activity cannot
     * know when this service reached the foreground; the service can, so it
     * makes the call.
     *
     * Returns false if the projection could not be created, leaving the
     * transition to report a refusal rather than taking the app down with it.
     */
    fun acceptProjectionConsent(resultCode: Int, data: Intent): Boolean {
        // Unconditionally, not through ensureForeground's level check:
        // Android 14 associates a projection grant with a startForeground of
        // type mediaProjection made AFTER that grant. A service that has been
        // foreground since an earlier camera mode skipped the re-call - and
        // getMediaProjection then threw for a consent the user had just
        // given. Re-declaring the same foreground is free; the association
        // is the point.
        foregroundLevel = FgLevel.NONE
        ensureForeground()
        FileLog.log("acceptProjectionConsent level=$foregroundLevel")
        return try {
            val manager = getSystemService(MediaProjectionManager::class.java)
            pendingFreshProjection = manager.getMediaProjection(resultCode, data)
            pendingFreshProjection != null
        } catch (e: Exception) {
            // SecurityException here means the foreground service was not
            // accepted as one of the mediaProjection type; anything else means
            // the token was refused. Neither is worth a crash.
            android.util.Log.e("SuperClone_Service", "getMediaProjection refused: ${e.message}")
            FileLog.log("getMediaProjection refused: ${e.javaClass.simpleName}: ${e.message}")
            pendingFreshProjection = null
            false
        }
    }

    /**
     * Which MIRROR_REASON_* [startFor] most recently failed for. Set just
     * before each of its `return false`s and read immediately afterward by
     * [applyPlan] - confined to the transition executor thread like the rest
     * of a transition's inner workings (unlike appliedMode/appliedProfile
     * above, which cross to the Listener thread), so no @Volatile here.
     */
    private var startForFailureReason: Int = Protocol.MIRROR_REASON_ENCODER_FAILED

    override fun onBind(intent: Intent?): IBinder = binder

    override fun onCreate() {
        super.onCreate()
        instance = this
        FileLog.init(this)
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_PREPARE -> ensureForeground()
            ACTION_KEEPALIVE -> ensureKeepalive()
        }
        return START_NOT_STICKY
    }

    fun setListener(value: Listener?) {
        listener = value
        value?.onCaptureState(isCapturing, if (isCapturing) "Mirror active" else "Mirror off")
    }

    /**
     * Clears the listener only if it is still [value]. A destroyed activity
     * calling plain setListener(null) from its onDestroy was wiping out the
     * listener a NEWLY created activity had just registered - the system
     * destroys the old instance well after the new one binds, so the last
     * write always belonged to the corpse, and the service was left running
     * consent flows against a launcher whose lifecycle was over.
     */
    fun clearListener(value: Listener) {
        if (listener === value) listener = null
    }

    // ---- The serialized transition executor -------------------------------
    //
    // Transitions run one at a time, on one thread.
    //
    // Revisions keep the PC's view honest; they do nothing about two
    // transitions executing at once. Clicking through three sources quickly
    // could start one, let the next in during a permission callback, and have
    // a third arrive while the first was rolling back - leaving the device
    // holding resources from three different modes.
    private val transitionExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "scln-transition").apply { isDaemon = true }
    }

    // One shared ticker for the repeating InProgress pulse - only one
    // transition ever runs at a time, so only one pulse is ever needed.
    private val progressTicker = Executors.newSingleThreadScheduledExecutor { r ->
        Thread(r, "scln-transition-progress").apply { isDaemon = true }
    }
    @Volatile private var progressFuture: ScheduledFuture<*>? = null
    @Volatile private var currentStage = Protocol.MIRROR_REASON_NONE

    // The newest thing asked for. A transition re-reads this at every point
    // where it waits, and abandons itself if it has been superseded - so
    // intermediate revisions may be skipped entirely, which is correct: the
    // user is asking about the destination, not the journey.
    @Volatile private var latestRevision = 0
    @Volatile private var latestMode = Protocol.MIRROR_MODE_FORWARD
    @Volatile private var latestProfile = Protocol.MIRROR_PROFILE_SMOOTH
    @Volatile private var latestUnsolicited = false

    /** The revision requestMode was last called with. Exposed so a
     *  tablet-local trigger (the on-screen "Mirror to PC" toggle) can reuse
     *  it rather than invent one of its own - revisions belong to the PC
     *  (spec Sec1), and a tablet-initiated change is instead reported
     *  unsolicited, which bypasses revision comparison entirely (spec Sec6). */
    val currentRevision: Int get() = latestRevision

    fun requestMode(revision: Int, mode: Int, profile: Int, unsolicited: Boolean = false) {
        // This line is the difference between "the tablet ignored the PC" and
        // a diagnosable fault. When the transition executor wedged, requests
        // arrived here and vanished without a trace, and the only observable
        // fact anywhere was a server-side timeout.
        android.util.Log.i("SuperClone_Service",
            "requestMode #$revision mode=$mode profile=$profile unsolicited=$unsolicited")
        FileLog.log("requestMode #$revision mode=$mode profile=$profile unsolicited=$unsolicited listener=${listener != null}")
        latestRevision = revision
        latestMode = mode
        latestProfile = profile
        latestUnsolicited = unsolicited
        transitionExecutor.execute { runTransition(revision) }
    }

    /** True while this transition is still the newest thing asked for. */
    private fun stillCurrent(revision: Int) = revision == latestRevision

    private fun runTransition(revision: Int) {
        if (!stillCurrent(revision)) return
        val fromMode = appliedMode
        val fromProfile = appliedProfile
        val toMode = latestMode
        val toProfile = latestProfile
        val unsolicited = latestUnsolicited
        val plan = planTransition(fromMode, fromProfile, toMode, toProfile)
        if (plan.tearDown.isEmpty() && plan.bringUp.isEmpty()) {
            report(revision, fromMode, fromProfile, Protocol.MIRROR_RESULT_APPLIED, Protocol.MIRROR_REASON_NONE, unsolicited)
            return
        }
        startProgress(revision, Protocol.MIRROR_REASON_NONE, unsolicited)
        try {
            applyPlan(revision, plan, fromMode, fromProfile, toMode, toProfile, unsolicited)
        } catch (t: Throwable) {
            // A transition that dies must still answer. An uncaught throwable
            // here evaporated on the executor thread: no report, no log, the
            // PC timing out against a tablet that believed nothing happened.
            // (Observed concretely: launch() on a destroyed activity's result
            // launcher throws IllegalStateException.)
            FileLog.log("transition #$revision threw ${t.javaClass.simpleName}: ${t.message}")
            report(revision, fromMode, fromProfile, Protocol.MIRROR_RESULT_ROLLED_BACK,
                Protocol.MIRROR_REASON_ACTIVITY_UNAVAILABLE, unsolicited)
        } finally {
            stopProgress()
        }
    }

    /** The one place applied state changes, and the one place a settled
     *  outcome is reported. By the time this runs, whatever this transition
     *  acquired is either fully live (Applied) or fully released
     *  (RolledBack/Stopped) - see applyPlan. */
    private fun report(revision: Int, mode: Int, profile: Int, result: Int, reason: Int, unsolicited: Boolean) {
        FileLog.log("report #$revision mode=$mode profile=$profile result=$result reason=$reason listener=${listener != null}")
        appliedMode = mode
        appliedProfile = profile
        listener?.onModeApplied(revision, mode, profile, result, reason, unsolicited)
    }

    private fun startProgress(revision: Int, stage: Int, unsolicited: Boolean) {
        currentStage = stage
        listener?.onModeProgress(revision, stage, unsolicited)
        progressFuture = progressTicker.scheduleWithFixedDelay({
            if (stillCurrent(revision)) listener?.onModeProgress(revision, currentStage, unsolicited)
        }, PROGRESS_PULSE_MS, PROGRESS_PULSE_MS, TimeUnit.MILLISECONDS)
    }

    /** Updates what the repeating pulse says without restarting its clock -
     *  spec Sec6 resets the PC's 8s timer on every accepted pulse regardless
     *  of stage, so changing the label here is enough. */
    private fun setStage(revision: Int, stage: Int, unsolicited: Boolean) {
        currentStage = stage
        listener?.onModeProgress(revision, stage, unsolicited)
    }

    /**
     * The activity's way of changing what the running pulse reports, from
     * inside a blocking prerequisite wait. Concretely: awaitForeground's
     * first attempt failing means the system refused to bring the app up -
     * the process is alive (pulses flow) but the WINDOW cannot appear, and
     * only the PC's shell-level wake can fix that. Progress alone told the
     * PC "alive, do not wake"; this stage tells it "alive AND stuck behind
     * the launcher - wake me". Sent immediately, not waiting for the next
     * pulse: the user is mid-click and every second reads as a hang.
     */
    fun noteStageAwaitingUserAction() {
        currentStage = Protocol.MIRROR_STAGE_AWAITING_USER_ACTION
        listener?.onModeProgress(latestRevision, currentStage, latestUnsolicited)
    }

    private fun stopProgress() {
        progressFuture?.cancel(false)
        progressFuture = null
    }

    private fun isCameraMode(mode: Int) =
        mode == Protocol.MIRROR_MODE_REVERSE_FRONT_CAMERA || mode == Protocol.MIRROR_MODE_REVERSE_BACK_CAMERA

    /**
     * Best effort at getting an activity back when the system has destroyed
     * it. The relaunch is refused on stock Android (background activity
     * starts) more often than granted; the poll then just times out and the
     * caller falls back rather than hanging. Runs on the transition executor,
     * never the main thread.
     */
    private fun awaitRebindListener(timeoutMs: Long): Listener? {
        listener?.let { return it }
        try {
            startActivity(
                Intent(this, MainActivity::class.java)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        } catch (e: Exception) {
            android.util.Log.w(tag, "activity relaunch refused: ${e.message}")
        }
        val deadline = android.os.SystemClock.elapsedRealtime() + timeoutMs
        while (android.os.SystemClock.elapsedRealtime() < deadline) {
            listener?.let { return it }
            Thread.sleep(100)
        }
        return listener
    }

    private fun movePlacement(placement: Placement): Boolean {
        val l = listener ?: awaitRebindListener(4_000)
        if (l != null) return l.movePlacement(placement)
        // No activity exists. BACKGROUND is trivially satisfied - a destroyed
        // activity is as backgrounded as an app gets. FOREGROUND is best
        // effort: the manifest's camera foreground-service type makes the
        // camera legal without a visible activity, so a transition that
        // wanted the window in front still deserves its try at the hardware
        // rather than a rollback over a window nobody is looking at.
        return true
    }

    private fun requestUserPrerequisites(mode: Int): Boolean {
        FileLog.log("prerequisites mode=$mode listener=${listener != null}")
        // Camera permission belongs to the app, not the activity. When it is
        // already granted there is no dialog to raise, so no activity is
        // needed - this is what lets camera switches and quality changes work
        // after the system has trimmed the UI.
        if (isCameraMode(mode) &&
            checkSelfPermission(android.Manifest.permission.CAMERA) ==
                android.content.pm.PackageManager.PERMISSION_GRANTED) {
            return true
        }
        val l = listener ?: awaitRebindListener(4_000) ?: return false
        return l.requestUserPrerequisites(mode)
    }

    /**
     * Applies one transition. Follows spec Sec4's sequence: satisfy what the
     * user must answer (activity forced to the foreground for it), re-check
     * the revision, ensure the foreground service, move the activity to its
     * final placement, re-check again, then acquire.
     */
    private fun applyPlan(
        revision: Int,
        plan: TransitionPlan,
        fromMode: Int,
        fromProfile: Int,
        toMode: Int,
        toProfile: Int,
        unsolicited: Boolean,
    ) {
        // Anything the user has to answer happens with the activity in
        // front, before the app is moved to wherever the target finally
        // wants it. The other order raises a consent dialog behind a
        // backgrounded app, where nobody can answer it.
        if (plan.bringUp.contains(Step.CAMERA_PERMISSION) || plan.bringUp.contains(Step.CONSENT)) {
            setStage(
                revision,
                if (plan.bringUp.contains(Step.CONSENT)) Protocol.MIRROR_STAGE_AWAITING_CONSENT
                else Protocol.MIRROR_STAGE_AWAITING_PERMISSION,
                unsolicited,
            )
            val granted = requestUserPrerequisites(toMode)
            if (!granted) {
                releaseUnusedProjection()
                report(
                    revision, fromMode, fromProfile, Protocol.MIRROR_RESULT_ROLLED_BACK,
                    if (plan.bringUp.contains(Step.CONSENT)) Protocol.MIRROR_REASON_CONSENT_DENIED
                    else Protocol.MIRROR_REASON_CAMERA_PERMISSION,
                    unsolicited,
                )
                return
            }
        }
        if (!stillCurrent(revision)) {
            // Overtaken right after the user answered. A freshly granted
            // MediaProjection nobody is going to use is a live token, not
            // nothing - release it rather than leave it for the next
            // transition to discover (spec: "release whatever this
            // transition already took"). The superseding transition asks
            // again itself if it needs one.
            releaseUnusedProjection()
            return
        }

        // The persistent foreground service (not the activity - that move is
        // next), so it exists before the activity is asked to move, for
        // every reverse target.
        if (toMode != Protocol.MIRROR_MODE_FORWARD) ensureForeground()

        setStage(revision, Protocol.MIRROR_STAGE_MOVING_ACTIVITY, unsolicited)
        val placement = requirementsFor(toMode).placement
        if (!movePlacement(placement)) {
            // Camera modes carry on: the manifest declares the camera
            // foreground-service type, which is precisely the mechanism that
            // makes the hardware legal without a visible activity, and
            // ensureForeground() has already run above. The old hard rollback
            // here is why switching "sometimes worked": it worked exactly when
            // the activity happened to be in front already, and the system
            // refuses to bring a backgrounded app forward on the PC's behalf -
            // so screen-to-camera failed every time while camera-to-camera
            // sailed. The camera open below is the real test; if the platform
            // does refuse a background camera after all, that failure is
            // reported as the camera's, which is what it would be.
            if (!isCameraMode(toMode)) {
                releaseUnusedProjection()
                report(revision, fromMode, fromProfile, Protocol.MIRROR_RESULT_ROLLED_BACK,
                    Protocol.MIRROR_REASON_ACTIVITY_UNAVAILABLE, unsolicited)
                return
            }
            android.util.Log.w(tag, "foreground move refused; camera FGS carries the mode")
        }
        if (!stillCurrent(revision)) {
            // Nothing capture-side has been acquired yet, so there is
            // nothing here to release. The placement move this transition
            // made is not undone either - the superseding transition makes
            // its own movePlacement call for wherever IT needs to be, which
            // corrects this one's as a side effect.
            releaseUnusedProjection()
            return
        }

        if (toMode == Protocol.MIRROR_MODE_FORWARD) {
            releaseUnusedProjection()
            stopCapture(Protocol.REV_STOP_USER, "Returned to drawing")
            report(revision, toMode, toProfile, Protocol.MIRROR_RESULT_APPLIED, Protocol.MIRROR_REASON_NONE, unsolicited)
            return
        }

        setStage(
            revision,
            if (isCameraMode(toMode)) Protocol.MIRROR_STAGE_OPENING_CAMERA else Protocol.MIRROR_STAGE_STARTING_ENCODER,
            unsolicited,
        )
        // A genuine entry into ReverseScreen needs a projection this object
        // has not spent yet (Sec4: a token cannot be reused for a second
        // createVirtualDisplay), which the existing `capture` - if any - can
        // never have, because reaching ReverseScreen from anywhere else is
        // exactly the case that requires one. startFor() owns building that
        // replacement; capture.applyMode() is only ever asked to become
        // something the running object can honestly deliver.
        val needsFreshCapture = plan.bringUp.contains(Step.CONSENT) || capture == null
        val attemptedCapture = capture
        val ok = if (needsFreshCapture) startFor(toMode, toProfile)
                 else attemptedCapture!!.applyMode(toMode, toProfile, plan.closeCameraFirst)
        // Captured right after the attempt, before any rollback below gets a
        // chance to run a SECOND applyMode/startFor call that would overwrite
        // the very reason value this is reading - the rollback restores a
        // working mode, it does not get to also rewrite why the ORIGINAL
        // target failed. `attemptedCapture` (not `capture`, which the fresh-
        // capture path may have already reassigned or nulled) is the object
        // that path's applyMode call above actually ran on.
        val failureReason = if (ok) Protocol.MIRROR_REASON_NONE
                             else if (needsFreshCapture) startForFailureReason
                             else attemptedCapture!!.lastFailureReason

        if (ok && !stillCurrent(revision)) {
            // Built successfully, but overtaken while building it. Only the
            // newest transition's outcome is reported, so this one reports
            // nothing - and what it just built is released so the queued
            // transition, which computes its own plan from appliedMode /
            // appliedProfile (still fromMode / fromProfile - untouched
            // above), does not find a camera or encoder it does not know
            // about. Nulled synchronously before stop() for the same reason
            // as stopCapture() above - the queued transition reads
            // `capture == null` on this same thread moments from now, and
            // must not see a stale, already-dead reference.
            val built = capture
            capture = null
            connectionManager = null
            built?.stop(Protocol.REV_STOP_USER, "Superseded before commit")
            return
        }
        if (ok) {
            report(revision, toMode, toProfile, Protocol.MIRROR_RESULT_APPLIED, Protocol.MIRROR_REASON_NONE, unsolicited)
        } else {
            // Restore what was last fully applied - never the half-built
            // state we were abandoning.
            val restoredMode: Int
            val restoredOk: Boolean
            if (fromMode == Protocol.MIRROR_MODE_FORWARD) {
                stopCapture(Protocol.REV_STOP_CAPTURE_ERROR, "Could not apply the requested mode")
                restoredMode = Protocol.MIRROR_MODE_FORWARD
                restoredOk = true
            } else {
                // `capture?.applyMode(...) ?: startFor(...)` looks like it
                // would try startFor() whenever applyMode "does not work",
                // but Elvis only falls through on null - a `false` return
                // from an existing, non-null capture would short-circuit the
                // whole expression to false and never attempt a fresh
                // rebuild. Spelled out instead: try the existing object
                // first (its own applyMode has already attempted its one
                // internal retry-to-previous by the time it returns false),
                // then fall back to a completely fresh build - which is also
                // what runs when there was no existing object to begin with.
                val existing = capture
                val restoredOnExisting = existing != null &&
                    existing.applyMode(fromMode, fromProfile, plan.closeCameraFirst)
                restoredOk = restoredOnExisting || startFor(fromMode, fromProfile)
                restoredMode = if (restoredOk) fromMode else Protocol.MIRROR_MODE_FORWARD
                if (!restoredOk) stopCapture(Protocol.REV_STOP_CAPTURE_ERROR, "Neither mode could be applied")
            }
            // Placement follows whichever mode was actually landed on. A
            // failed attempt at a target whose placement differs from
            // fromMode's already moved the app there (step 6, above) - that
            // move must not be left stranding the activity now that the
            // transition is settling on something else.
            movePlacement(requirementsFor(restoredMode).placement)
            report(
                revision, restoredMode, fromProfile,
                if (restoredOk) Protocol.MIRROR_RESULT_ROLLED_BACK else Protocol.MIRROR_RESULT_STOPPED,
                failureReason, unsolicited,
            )
        }
    }

    private fun releaseUnusedProjection() {
        pendingFreshProjection?.let { try { it.stop() } catch (_: Exception) {} }
        pendingFreshProjection = null
    }

    /**
     * Builds a fresh ReverseCapture for [toMode]/[toProfile] and starts it -
     * either because nothing is running yet, or because the target needs a
     * MediaProjection the current object cannot honestly reuse. Tears down
     * whatever capture is currently live first, including its network
     * session: the reverse video socket is not modelled as a Step in
     * MirrorState, and rebuilding it costs a brief reconnect, not
     * correctness - the PC's own reconnect-window handling (spec Sec6)
     * already exists for exactly this kind of blink.
     *
     * [pendingFreshProjection], if set, is consumed here for a screen
     * target; a camera target runs with no MediaProjection at all, matching
     * ModeRequirements.needsProjectionConsent = false for camera modes.
     */
    private fun startFor(toMode: Int, toProfile: Int): Boolean {
        // Reset for this attempt so a stale reason from an earlier, unrelated
        // transition cannot leak into a failure path below that does not set
        // its own (the two early `return false`s are internal-invariant
        // violations that should not be reachable from a real target, not
        // ones the design has a dedicated reason for).
        startForFailureReason = Protocol.MIRROR_REASON_ENCODER_FAILED
        val source = ReverseCapture.sourceForMode(toMode) ?: return false

        // Bump first: any notification from the object about to be replaced,
        // whenever it actually runs (it is posted async - see the class
        // comment on captureGeneration), compares against a generation that
        // has already moved on and becomes a no-op instead of clobbering
        // what this call is about to build.
        val myGeneration = ++captureGeneration
        capture?.stop(Protocol.REV_STOP_USER, "Rebuilding for a fresh capture session")
        // Nulled synchronously (same reasoning as stopCapture() and the
        // superseded-cleanup branch above) rather than left to the old
        // object's posted onStopped closure - `capture` is reassigned to
        // the new candidate a few lines down on this same thread, so
        // nothing outside this function ever observes the gap, but leaving
        // a stale reference here even briefly is the exact inconsistency
        // this fix removes everywhere else.
        capture = null
        connectionManager?.stop(Protocol.REV_STOP_USER, "Rebuilding for a fresh capture session")
        connectionManager = null

        val projection: MediaProjection? = if (toMode == Protocol.MIRROR_MODE_REVERSE_SCREEN) {
            pendingFreshProjection ?: run {
                Log.e(tag, "startFor: screen target with no fresh MediaProjection granted")
                return false
            }
        } else {
            null
        }
        pendingFreshProjection = null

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

        val candidate = ReverseCapture(
            projection,
            manager,
            resources.displayMetrics,
            onStopped = { detail ->
                if (captureGeneration == myGeneration) {
                    capture = null
                    connectionManager = null
                    appliedMode = Protocol.MIRROR_MODE_FORWARD
                    listener?.onCaptureState(false, detail)
                    finishForeground()
                }
            },
            // The camera source reaches CameraManager through this; the
            // service outlives the activity, so it is the right Context.
            context = applicationContext,
        )
        capture = candidate
        if (!candidate.start(toProfile, source)) {
            startForFailureReason = candidate.lastFailureReason
            if (captureGeneration == myGeneration) capture = null
            manager.stop(Protocol.REV_STOP_CAPTURE_ERROR, "Reverse capture failed to start")
            connectionManager = null
            try { projection?.stop() } catch (_: Exception) {}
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
            // Null synchronously, before issuing stop() - not after it,
            // and not left to its posted onStopped closure. That closure
            // only runs later on the main looper, and applyPlan's acquire
            // step reads `capture == null` synchronously on the transition
            // executor to decide whether a target needs a fresh capture
            // object. On Forward -> Camera in particular - the one target
            // whose plan carries no Step.CONSENT, so nothing makes the next
            // transition wait for that closure - a stale non-null `capture`
            // here would route straight into `capture!!.applyMode(...)` on
            // an object whose `running` is already false, which returns
            // false immediately and reports RolledBack/Stopped without ever
            // attempting the camera. `active` still holds the reference
            // stop() needs, so nulling the field first costs nothing.
            capture = null
            connectionManager = null
            active.stop(reasonCode, detail)
        } else {
            connectionManager?.stop(reasonCode, detail)
            connectionManager = null
            // Reset before notifying, not after: this branch runs whenever
            // stopCapture() is called with nothing actually capturing -
            // including applyPlan's rollback-during-rollback path
            // (startFor() failing during the Forward-mode-not-restored
            // branch, reachable from a failed startFor at :393) - and
            // appliedMode/appliedProfile otherwise keep whatever the
            // pre-transition mode was. onCaptureState below reports
            // unsolicited Stopped carrying that stale mode (MainActivity's
            // listener reads service.appliedMode straight off this object),
            // so the PC paints "Tablet screen -> PC" for a capture that was
            // just torn down and nothing replaced it.
            appliedMode = Protocol.MIRROR_MODE_FORWARD
            appliedProfile = Protocol.MIRROR_PROFILE_SMOOTH
            listener?.onCaptureState(false, detail)
            finishForeground()
        }
    }

    override fun onDestroy() {
        if (instance === this) instance = null
        listener = null
        capture?.stop(Protocol.REV_STOP_ACTIVITY, "Capture service destroyed")
        capture = null
        connectionManager?.stop(Protocol.REV_STOP_ACTIVITY, "Capture service destroyed")
        connectionManager = null
        transitionExecutor.shutdownNow()
        progressTicker.shutdownNow()
        super.onDestroy()
    }

    // What kind of foreground this service currently holds. The plain
    // boolean conflated "foreground at all" with "foreground with the types
    // capture needs" - and the keepalive (connected-device only) satisfied
    // the boolean, so ensureForeground() skipped the upgrade and the very
    // next getMediaProjection threw SecurityException: consent that the user
    // had just GRANTED was reported to the PC as denied, three milliseconds
    // apart in the file log.
    private object FgLevel { const val NONE = 0; const val KEEPALIVE = 1; const val CAPTURE = 2 }
    @Volatile private var foregroundLevel = FgLevel.NONE

    private fun ensureForeground() {
        if (foregroundLevel == FgLevel.CAPTURE) return
        ensureChannel()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(
                NOTIFICATION_ID,
                buildNotification("Your tablet screen is being captured", continueAction = false),
                android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
                    or android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA
                    or android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE,
            )
        } else {
            startForeground(NOTIFICATION_ID, buildNotification("Your tablet screen is being captured", continueAction = false))
        }
        foregroundLevel = FgLevel.CAPTURE
        foreground = true
    }

    /**
     * Foreground for connectivity alone, declared as such. This tablet
     * freezes cached background processes outright: the moment the activity
     * hid in forward mode, the reconnect thread stopped being scheduled, the
     * PC lost every path to the device, and each dashboard click died with
     * "could not reach the tablet". A connected-device foreground service is
     * the honest description of what is being kept alive - a live USB link -
     * and it is what keeps the process schedulable while the app is behind.
     * The capture paths still run the full ensureForeground(); this one
     * never downgrades an existing capture foreground.
     */
    private fun ensureKeepalive() {
        if (foregroundLevel != FgLevel.NONE) return
        ensureChannel()
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(
                    NOTIFICATION_ID,
                    buildNotification("Connected to the PC", continueAction = false),
                    android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE,
                )
            } else {
                startForeground(NOTIFICATION_ID, buildNotification("Connected to the PC", continueAction = false))
            }
            foregroundLevel = FgLevel.KEEPALIVE
            foreground = true
        } catch (e: Exception) {
            // Refused (background FGS-start restrictions). The process then
            // simply keeps today's behavior; the next activity launch tries
            // again from the foreground, where it is always allowed.
            android.util.Log.w(tag, "keepalive foreground refused: ${e.message}")
        }
    }

    private fun ensureChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            getSystemService(NotificationManager::class.java).createNotificationChannel(
                NotificationChannel(
                    CHANNEL_ID,
                    "Tablet mirroring",
                    NotificationManager.IMPORTANCE_LOW,
                ),
            )
        }
    }

    /**
     * Rebuilds the persistent notification with a "Continue" action whose
     * PendingIntent brings the activity forward - the documented fallback
     * (spec Sec4) for when `FLAG_ACTIVITY_REORDER_TO_FRONT` alone does not
     * survive Android's background-activity-start restrictions. A full-
     * screen intent is deliberately not used; that mechanism is for calls
     * and alarms and is restricted accordingly.
     */
    fun postContinueNotification() {
        if (!foreground) return
        getSystemService(NotificationManager::class.java)
            .notify(NOTIFICATION_ID, buildNotification("Tap Continue to finish switching modes", continueAction = true))
    }

    /** Reverts the notification to its resting text once the activity has
     *  answered, so "Continue" does not linger after it has nothing to do. */
    fun clearContinueNotification() {
        if (!foreground) return
        getSystemService(NotificationManager::class.java)
            .notify(NOTIFICATION_ID, buildNotification("Your tablet screen is being captured", continueAction = false))
    }

    private fun buildNotification(text: String, continueAction: Boolean): android.app.Notification {
        val launch = Intent(this, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_REORDER_TO_FRONT or Intent.FLAG_ACTIVITY_NEW_TASK
        }
        val pending = PendingIntent.getActivity(
            this, 0, launch,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val builder = NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.stat_sys_upload)
            .setContentTitle("SuperClone - Mirror to PC")
            .setContentText(text)
            .setOngoing(true)
            .setContentIntent(pending)
        if (continueAction) builder.addAction(0, "Continue", pending)
        return builder.build()
    }

    private fun finishForeground() {
        if (foreground) stopForeground(STOP_FOREGROUND_REMOVE)
        foreground = false
        stopSelf()
    }

    companion object {
        /**
         * The running service, reachable without a binder. Huawei destroys
         * backgrounded activities freely while leaving the process and this
         * service alive; the destroyed activity's ConnectionManager keeps
         * carrying the session, but its binder reference was nulled in its
         * onDestroy - so every mirror request it relayed bounced off a null
         * and the PC was told "activity unavailable" about a service that
         * was running the whole time. Same-process singleton; no IPC.
         */
        @Volatile var instance: ReverseCaptureService? = null
            private set

        const val ACTION_PREPARE = "com.superclone.client.PREPARE_REVERSE_CAPTURE"
        const val ACTION_KEEPALIVE = "com.superclone.client.KEEPALIVE"
        private const val NOTIFICATION_ID = 0x5343
        private const val CHANNEL_ID = "superclone_reverse_capture"
        private const val PROGRESS_PULSE_MS = 2_000L
    }
}
