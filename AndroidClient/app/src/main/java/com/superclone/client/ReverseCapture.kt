package com.superclone.client

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.media.projection.MediaProjection
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.util.DisplayMetrics
import android.util.Log
import android.view.Surface
import com.superclone.client.connection.ReverseConnectionManager
import com.superclone.client.protocol.Protocol
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicBoolean

/** MediaProjection -> surface AVC encoder -> independent reverse session. */
class ReverseCapture(
    // Null when this object will only ever run a camera. ModeRequirements
    // (MirrorState.kt) says camera modes need no projection consent, so
    // nothing upstream asks for one before building a camera-only instance -
    // makeSource() below refuses to build a ScreenSource without it, which is
    // the only place a null actually has to be handled.
    private val projection: MediaProjection?,
    private val connectionManager: ReverseConnectionManager,
    private val metrics: DisplayMetrics,
    private val onStopped: (String) -> Unit,
    private val context: android.content.Context? = null,
) {
    companion object {
        // Which physical source to capture from. This used to live in
        // Protocol.kt as MIRROR_SRC_*, but the wire no longer carries a
        // separate source byte - MIRROR_MODE_* folds direction and source
        // into one field (see Protocol.kt). The source concept is still
        // useful internally (it is what makeSource() dispatches on), so it
        // moved here rather than disappearing; the values are unchanged.
        const val SOURCE_SCREEN = 0
        const val SOURCE_CAMERA_FRONT = 1
        const val SOURCE_CAMERA_BACK = 2

        /**
         * Maps a wire Mode to the source vocabulary above. Null for Forward,
         * which has no reverse source at all - callers that reach here with
         * Forward have already mishandled it upstream (ReverseCaptureService
         * never calls into a ReverseCapture for a Forward target; it stops
         * one instead).
         */
        fun sourceForMode(mode: Int): Int? = when (mode) {
            Protocol.MIRROR_MODE_REVERSE_SCREEN -> SOURCE_SCREEN
            Protocol.MIRROR_MODE_REVERSE_FRONT_CAMERA -> SOURCE_CAMERA_FRONT
            Protocol.MIRROR_MODE_REVERSE_BACK_CAMERA -> SOURCE_CAMERA_BACK
            else -> null
        }
    }

    private data class AvcLevelLimit(val value: Int, val maxFrameMbs: Int, val maxMbsPerSecond: Int)
    private data class EncoderChoice(
        val name: String,
        val width: Int,
        val height: Int,
        val fps: Int,
        val bitrate: Int,
        val profile: Int,
        val level: Int,
    )

    private val tag = "SuperClone_RevCapture"
    private val running = AtomicBoolean(false)
    private val stopRequested = AtomicBoolean(false)
    private val callbackHandler = Handler(Looper.getMainLooper())
    private val csdLock = Any()
    private var cachedCsd = ByteArray(0)
    @Volatile private var requestedGeneration = 0
    private var handledGeneration = -1

    private var encoder: MediaCodec? = null
    private var inputSurface: Surface? = null
    private var drainThread: Thread? = null

    private val projectionCallback = object : MediaProjection.Callback() {
        override fun onStop() {
            stop(
                Protocol.REV_STOP_PROJECTION_REVOKED,
                "MediaProjection permission was revoked by Android",
                stopProjection = false,
            )
        }
    }

    private val requestIdrPending = AtomicBoolean(false)
    val isRunning: Boolean get() = running.get()

    fun requestIdr() {
        requestIdrPending.set(true)
    }

    /**
     * Which MIRROR_REASON_* the most recent failed start()/applyMode() call
     * failed for. Set just before each `return false` that can be reached
     * from a failing start()/applyMode(), read by the caller immediately
     * after - never during a later, unrelated attempt (in particular,
     * applyMode's own restore-the-previous-profile retry must not be
     * allowed to overwrite the reason the ORIGINAL target failed for, since
     * that retry can itself fail or succeed for a completely different
     * reason). Defaults to ENCODER_FAILED, the fallback for the codec
     * exceptions this was never distinguishing before.
     */
    @Volatile var lastFailureReason: Int = Protocol.MIRROR_REASON_ENCODER_FAILED; private set

    /** The profile and source actually running, for the status the PC believes. */
    @Volatile var appliedProfile: Int = Protocol.MIRROR_PROFILE_SMOOTH; private set
    @Volatile var appliedSource: Int = SOURCE_SCREEN; private set
    @Volatile var appliedWidth: Int = 0; private set
    @Volatile var appliedHeight: Int = 0; private set
    @Volatile var appliedFps: Int = 0; private set
    // Degrees the PC must turn the picture by. A camera sensor sits at a fixed
    // angle to the device and there is nowhere on this side to correct it.
    @Volatile var appliedRotation: Int = 0; private set

    private var source: ReverseSource? = null

    // The camera needs a Context to reach CameraManager. Screen capture does
    // not, so a caller that only ever mirrors the screen can leave it out.
    private fun makeSource(which: Int): ReverseSource? = when (which) {
        SOURCE_SCREEN -> {
            val proj = projection
            if (proj == null) {
                Log.e(tag, "Screen source needs a MediaProjection - none was supplied")
                null
            } else {
                ScreenSource(proj, metrics.densityDpi, callbackHandler)
            }
        }
        SOURCE_CAMERA_FRONT, SOURCE_CAMERA_BACK -> {
            val ctx = context
            if (ctx == null) {
                Log.e(tag, "Camera source needs a Context - none was supplied")
                null
            } else {
                CameraSource(
                    ctx,
                    if (which == SOURCE_CAMERA_FRONT)
                        android.hardware.camera2.CameraCharacteristics.LENS_FACING_FRONT
                    else
                        android.hardware.camera2.CameraCharacteristics.LENS_FACING_BACK,
                )
            }
        }
        else -> null
    }

    /**
     * Applies a target (mode, profile) to an already-running capture -
     * i.e. every ReverseCaptureService.applyPlan transition except the very
     * first start (that one has no capture object yet; see
     * ReverseCaptureService.startFor) and any move to Forward (which stops
     * the capture instead of asking it to become something else).
     *
     * Named and re-keyed from the reverse pipeline's previous reconfigure():
     * that compared raw sources directly, which is exactly the "own field,
     * own apply path" pattern the whole redesign exists to remove. This
     * compares modes, so MirrorState's (mode, profile) pair is the one
     * thing anything asks "did this change".
     *
     * [closeCameraFirst] mirrors the design doc's camera-to-camera flag but
     * does not currently branch behaviour: stopEncoderOnly() below already
     * closes whatever is running before startEncoder() opens the next thing
     * for every case, not only camera-to-camera, which keeps one order
     * instead of two (Sec4's own reasoning for camera-to-camera, generalised
     * here). It costs a same-source profile change a session rebuild that
     * Sec4 says should be avoidable ("the encoder is rebuilt against the
     * same VirtualDisplay") - a known, documented gap; see the task report.
     *
     * Keeps reconfigure()'s shape otherwise: prove the new profile is
     * buildable before touching anything live, and if the rebuild itself
     * still fails, try to rebuild what was working before returning to the
     * caller. That means a failed change is very often already restored by
     * the time ReverseCaptureService.applyPlan gets control back and tries
     * its own rollback - which is safe to run anyway, because re-applying an
     * already-current (mode, profile) below is a same-state no-op.
     *
     * Returns true only once (toMode, toProfile) is what is actually running.
     */
    fun applyMode(toMode: Int, toProfile: Int, @Suppress("UNUSED_PARAMETER") closeCameraFirst: Boolean): Boolean {
        if (!running.get()) return false
        val newSource = sourceForMode(toMode) ?: run {
            Log.e(tag, "applyMode: mode $toMode has no reverse source")
            return false
        }
        if (toMode == Protocol.MIRROR_MODE_REVERSE_SCREEN && appliedSource != SOURCE_SCREEN) {
            // A projection token cannot be reused for a second
            // createVirtualDisplay (Sec4). Reaching here means the caller
            // tried to switch this object to screen capture without a fresh
            // consent grant - ReverseCaptureService.applyPlan must instead
            // route a genuine entry into ReverseScreen through startFor()
            // with a newly granted MediaProjection. Refuse rather than hand
            // MediaProjection a call it will reject less legibly.
            Log.e(tag, "applyMode: cannot switch to screen without a fresh consent token")
            return false
        }
        if (newSource == appliedSource && toProfile == appliedProfile) return true
        val previousProfile = appliedProfile
        val previousSource = appliedSource
        if (chooseEncoder(toProfile) == null) {
            Log.w(tag, "applyMode: profile $toProfile unsupported - staying on $previousProfile")
            lastFailureReason = Protocol.MIRROR_REASON_PROFILE_UNSUPPORTED
            return false
        }
        stopEncoderOnly()
        if (startEncoder(toProfile, newSource, keepSession = true)) return true
        // startEncoder just set lastFailureReason for THIS failure - capture
        // it now, because the restore attempt below calls startEncoder again
        // and would otherwise overwrite it with whatever the restore hits
        // (which may be a completely different reason, or none at all).
        val targetFailureReason = lastFailureReason
        Log.w(tag, "applyMode: mode $toMode/profile $toProfile failed - restoring $previousSource/$previousProfile")
        if (startEncoder(previousProfile, previousSource, keepSession = true)) {
            lastFailureReason = targetFailureReason
            return false
        }
        // Neither works: the encoder is gone and there is nothing to fall back
        // to, so end the session rather than report a mirror that is not running.
        lastFailureReason = targetFailureReason
        stop(Protocol.REV_STOP_CAPTURE_ERROR, "Encoder could not be rebuilt")
        return false
    }

    /** Returns true only after encoder, callback, and VirtualDisplay are live. */
    fun start(
        mirrorProfile: Int = Protocol.MIRROR_PROFILE_SMOOTH,
        mirrorSource: Int = SOURCE_SCREEN,
    ): Boolean {
        if (!running.compareAndSet(false, true)) return false
        stopRequested.set(false)
        return startEncoder(mirrorProfile, mirrorSource)
    }

    // `keepSession` is set while reconfiguring: a profile that fails to build
    // must not take the user's consent and the network session down with it,
    // because the caller is about to try the profile that was working.
    private fun startEncoder(
        mirrorProfile: Int,
        mirrorSource: Int,
        keepSession: Boolean = false,
    ): Boolean {
        stopRequested.set(false)
        // Default for this attempt. Overwritten below at the two points that
        // are not a generic codec failure; a MediaCodec/source exception
        // caught further down leaves this as-is, which is the honest answer
        // for those - they really are the encoder failing to come up.
        lastFailureReason = Protocol.MIRROR_REASON_ENCODER_FAILED
        var choice = chooseEncoder(mirrorProfile) ?: run {
            lastFailureReason = Protocol.MIRROR_REASON_PROFILE_UNSUPPORTED
            return failStart("No AVC surface encoder supports profile $mirrorProfile", keepSession)
        }

        // Ask the source what it can really deliver before building anything.
        // The profile names a target; a camera answers with the nearest size it
        // owns, and the encoder must be configured for that rather than for the
        // target - a mismatch fails the capture session with no useful error.
        val probe = makeSource(mirrorSource)
        if (probe != null) {
            val fit = probe.preferredSize(choice.width, choice.height)
            if (fit.width != choice.width || fit.height != choice.height) {
                Log.i(tag, "Source offers ${fit.width}x${fit.height} for ${choice.width}x${choice.height}")
                choice = chooseEncoderForSize(mirrorProfile, fit.width, fit.height) ?: run {
                    lastFailureReason = Protocol.MIRROR_REASON_PROFILE_UNSUPPORTED
                    return failStart("No encoder for the size ${probe.label} offers", keepSession)
                }
            }
        }
        val codec = try {
            MediaCodec.createByCodecName(choice.name)
        } catch (e: Exception) {
            return failStart("Cannot create ${choice.name}: ${e.message}", keepSession)
        }

        try {
            val format = MediaFormat.createVideoFormat(
                MediaFormat.MIMETYPE_VIDEO_AVC,
                choice.width,
                choice.height,
            ).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, choice.bitrate)
                setInteger(MediaFormat.KEY_FRAME_RATE, choice.fps)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
                setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
                setInteger(MediaFormat.KEY_PRIORITY, 0)
                setInteger(MediaFormat.KEY_OPERATING_RATE, choice.fps)
                setInteger(MediaFormat.KEY_PROFILE, choice.profile)
                setInteger(MediaFormat.KEY_LEVEL, choice.level)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    setFloat("max-fps-to-encoder", choice.fps.toFloat())
                }
                setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 1_000_000L / choice.fps)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                }
            }
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            inputSurface = codec.createInputSurface()
            codec.start()
            encoder = codec

            // targetSdk 34 requires this callback before createVirtualDisplay().
            // Camera sources have no projection to register against - and per
            // ModeRequirements need none - so this is a no-op for them.
            projection?.registerCallback(projectionCallback, callbackHandler)
            val newSource = makeSource(mirrorSource)
                ?: throw IllegalStateException("No source for $mirrorSource")
            if (!newSource.start(inputSurface!!, choice.width, choice.height)) {
                // The source itself refused - a missing camera, one already
                // held by another app, or a configure timeout (see
                // CameraSource.start). Distinct from the codec exceptions
                // this try/catch also handles, which stay ENCODER_FAILED.
                if (mirrorSource == SOURCE_CAMERA_FRONT || mirrorSource == SOURCE_CAMERA_BACK) {
                    lastFailureReason = Protocol.MIRROR_REASON_CAMERA_UNAVAILABLE
                }
                throw IllegalStateException("${newSource.label} source failed to start")
            }
            source = newSource

            // Only now is any of this true. Setting it earlier meant a start
            // that failed still reported the profile it had hoped for, which is
            // exactly the lie the applied/requested split exists to prevent.
            appliedSource = mirrorSource
            appliedProfile = mirrorProfile
            appliedWidth = choice.width
            appliedHeight = choice.height
            appliedFps = choice.fps
            appliedRotation = newSource.rotationDegrees

            drainThread = Thread({ drainLoop(codec) }, "scln-reverse-encoder-drain").apply {
                isDaemon = true
                start()
            }
            requestSyncFrame(codec)
            Log.i(
                tag,
                "Started ${choice.name} ${choice.width}x${choice.height}@${choice.fps} " +
                    "${choice.bitrate / 1_000_000.0}Mbit/s profile=${choice.profile} level=${choice.level}",
            )
            return true
        } catch (e: Exception) {
            try { codec.stop() } catch (_: Exception) {}
            try { codec.release() } catch (_: Exception) {}
            encoder = null
            return failStart("Encoder/VirtualDisplay start failed: ${e.message}", keepSession)
        }
    }

    fun onSessionGeneration(generation: Int) {
        requestedGeneration = generation
    }

    fun stop(
        reasonCode: Int,
        detail: String,
        stopProjection: Boolean = true,
    ) {
        if (!running.compareAndSet(true, false)) return
        stopRequested.set(true)
        try { drainThread?.join(750) } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        drainThread = null
        try { source?.stop() } catch (_: Exception) {}
        source = null
        try { encoder?.stop() } catch (_: Exception) {}
        try { encoder?.release() } catch (_: Exception) {}
        encoder = null
        try { inputSurface?.release() } catch (_: Exception) {}
        inputSurface = null
        try { projection?.unregisterCallback(projectionCallback) } catch (_: Exception) {}

        // This is a separate socket, so the bounded control flush cannot stall pen input.
        connectionManager.stop(reasonCode, detail)
        if (stopProjection) {
            try { projection?.stop() } catch (_: Exception) {}
        }
        synchronized(csdLock) { cachedCsd = ByteArray(0) }
        Log.i(tag, "Stopped: $detail")
        callbackHandler.post { onStopped(detail) }
    }

    /**
     * Tears down encoder, surface and VirtualDisplay only.
     *
     * Deliberately leaves the MediaProjection consent and the network session
     * alone: a profile change must not cost the user a second Allow dialog, and
     * the PC should not see the mirror disconnect and reconnect for what is
     * meant to be a settings change.
     */
    private fun stopEncoderOnly() {
        stopRequested.set(true)
        try { drainThread?.join(750) } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        drainThread = null
        try { source?.stop() } catch (_: Exception) {}
        source = null
        try { encoder?.stop() } catch (_: Exception) {}
        try { encoder?.release() } catch (_: Exception) {}
        encoder = null
        try { inputSurface?.release() } catch (_: Exception) {}
        inputSurface = null
        try { projection?.unregisterCallback(projectionCallback) } catch (_: Exception) {}
        synchronized(csdLock) { cachedCsd = ByteArray(0) }
    }

    private fun failStart(detail: String, keepSession: Boolean = false): Boolean {
        stopRequested.set(true)
        try { source?.stop() } catch (_: Exception) {}
        source = null
        try { inputSurface?.release() } catch (_: Exception) {}
        inputSurface = null
        try { projection?.unregisterCallback(projectionCallback) } catch (_: Exception) {}
        // During a reconfigure the caller still has a profile to fall back to,
        // so the consent and the session have to survive this failure. Ending
        // the projection here would make a rejected profile cost the user a
        // fresh Allow dialog.
        if (!keepSession) {
            running.set(false)
            try { projection?.stop() } catch (_: Exception) {}
        }
        Log.e(tag, detail)
        return false
    }

    private fun drainLoop(codec: MediaCodec) {
        val info = MediaCodec.BufferInfo()
        var bootstrapPending = true
        var statStarted = android.os.SystemClock.elapsedRealtime()
        var statFrames = 0
        var statBytes = 0L
        while (!stopRequested.get()) {
            val generation = requestedGeneration
            if (generation != handledGeneration || requestIdrPending.compareAndSet(true, false)) {
                handledGeneration = generation
                bootstrapPending = true
                requestSyncFrame(codec)
            }

            val index = try {
                codec.dequeueOutputBuffer(info, 10_000)
            } catch (_: IllegalStateException) {
                return
            }
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                cacheCsdFromFormat(codec.outputFormat)
                continue
            }
            if (index < 0) continue

            try {
                val buffer = codec.getOutputBuffer(index)
                if (buffer == null || info.size <= 0) continue
                val data = copyBuffer(buffer, info.offset, info.size)
                val codecConfig = info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0
                val keyframe = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                if (codecConfig) {
                    cacheCsd(data)
                    continue
                }

                var payload = data
                var flags = 0
                if (keyframe) {
                    val csd = synchronized(csdLock) { cachedCsd.copyOf() }
                    if (csd.isNotEmpty()) payload = csd + data
                    flags = Protocol.FLAG_VIDEO_CONFIG or Protocol.FLAG_VIDEO_KEYFRAME
                }
                val sent = connectionManager.sendVideo(payload, flags)
                if (sent) {
                    if (keyframe && bootstrapPending) bootstrapPending = false
                    statFrames += 1
                    statBytes += payload.size
                } else if (keyframe && bootstrapPending) {
                    requestSyncFrame(codec)
                }

                val now = android.os.SystemClock.elapsedRealtime()
                val elapsed = now - statStarted
                if (elapsed >= 5_000) {
                    Log.i(
                        tag,
                        "${statFrames * 1000.0 / elapsed}fps " +
                            "${statBytes * 8.0 / elapsed / 1000.0}Mbit/s " +
                            "shed=${connectionManager.droppedFrames}/${connectionManager.droppedGops}gop " +
                            "session=${connectionManager.hasSession}",
                    )
                    statStarted = now
                    statFrames = 0
                    statBytes = 0
                }
            } catch (e: Exception) {
                Log.w(tag, "Drain error: ${e.message}")
            } finally {
                try { codec.releaseOutputBuffer(index, false) } catch (_: Exception) {}
            }
        }
    }

    private fun cacheCsdFromFormat(format: MediaFormat) {
        val chunks = ArrayList<ByteArray>()
        for (key in arrayOf("csd-0", "csd-1")) {
            format.getByteBuffer(key)?.let { chunks.add(normalizeCsd(readRemaining(it))) }
        }
        if (chunks.isNotEmpty()) synchronized(csdLock) { cachedCsd = chunks.reduce { a, b -> a + b } }
    }

    private fun cacheCsd(bytes: ByteArray) {
        synchronized(csdLock) { cachedCsd = normalizeCsd(bytes) }
    }

    private fun normalizeCsd(bytes: ByteArray): ByteArray {
        val annexB = bytes.size >= 4 && bytes[0] == 0.toByte() && bytes[1] == 0.toByte() &&
            ((bytes[2] == 0.toByte() && bytes[3] == 1.toByte()) || bytes[2] == 1.toByte())
        return if (annexB) bytes else byteArrayOf(0, 0, 0, 1) + bytes
    }

    private fun copyBuffer(buffer: ByteBuffer, offset: Int, size: Int): ByteArray {
        val copy = buffer.duplicate()
        copy.position(offset)
        copy.limit(offset + size)
        return ByteArray(size).also { copy.get(it) }
    }

    private fun readRemaining(buffer: ByteBuffer): ByteArray {
        val copy = buffer.duplicate()
        return ByteArray(copy.remaining()).also { copy.get(it) }
    }

    private fun requestSyncFrame(codec: MediaCodec) {
        try {
            codec.setParameters(Bundle().apply {
                putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0)
            })
        } catch (e: Exception) {
            Log.w(tag, "IDR request failed: ${e.message}")
        }
    }

    /**
     * Picks an encoder configuration for one of the three mirror profiles.
     *
     * This used to ignore the profile entirely: it walked one list of sizes from
     * largest down and returned the first that worked at 60 or 30 fps. On this
     * tablet the two largest are unsupported and 1920x1080 passes at 30, so it
     * returned 1920x1080@30 every single time - 1280x800@60 sat below it in the
     * list and was never reached. The dashboard offered three choices and the
     * encoder honoured none of them.
     *
     * Each profile now brings its own candidates, largest first, so a fallback
     * still lands somewhere sensible when the preferred size is unsupported.
     */
    /**
     * Same selection, but for one size the source has already committed to.
     * Used when a camera answers `preferredSize` with something other than the
     * profile's target: the encoder has to match the source exactly or the
     * capture session will not configure.
     */
    private fun chooseEncoderForSize(mirrorProfile: Int, w: Int, h: Int): EncoderChoice? =
        chooseEncoder(mirrorProfile, arrayOf(w to h))

    private fun chooseEncoder(
        mirrorProfile: Int,
        sizeOverride: Array<Pair<Int, Int>>? = null,
    ): EncoderChoice? {
        // 1280x800 is this panel's aspect and, at 60, the only rate the software
        // encoder genuinely sustains. 1920x1080@60 is rejected outright by
        // areSizeAndRateSupported, which is why MAX asks for what is achievable
        // instead of naming a number it cannot hold.
        val sizes = sizeOverride ?: when (mirrorProfile) {
            Protocol.MIRROR_PROFILE_SMOOTH -> arrayOf(
                1280 to 800, 1280 to 720, 1152 to 720, 1024 to 640, 960 to 600,
            )
            else -> arrayOf(
                1920 to 1200, 1920 to 1080, 1600 to 1000, 1280 to 800, 1280 to 720,
            )
        }
        val levelLimits = arrayOf(
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel3, 1620, 40500),
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel31, 3600, 108000),
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel32, 5120, 216000),
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel4, 8192, 245760),
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel41, 8192, 245760),
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel42, 8704, 522240),
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel5, 22080, 589824),
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel51, 36864, 983040),
            AvcLevelLimit(MediaCodecInfo.CodecProfileLevel.AVCLevel52, 36864, 2073600),
        )
        val profiles = intArrayOf(
            MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline,
            MediaCodecInfo.CodecProfileLevel.AVCProfileMain,
            MediaCodecInfo.CodecProfileLevel.AVCProfileHigh,
        )
        for (info in MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos) {
            if (!info.isEncoder || !info.supportedTypes.any { it.equals(MediaFormat.MIMETYPE_VIDEO_AVC, true) }) continue
            val caps = try { info.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC) } catch (_: Exception) { continue }
            if (!caps.colorFormats.contains(MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)) continue
            val video = caps.videoCapabilities
            for ((candidateWidth, candidateHeight) in sizes) {
                val width = candidateWidth / video.widthAlignment * video.widthAlignment
                val height = candidateHeight / video.heightAlignment * video.heightAlignment
                val fps = when (mirrorProfile) {
                    // Smooth exists to be 60. Anything slower defeats the point,
                    // so fall to the next (smaller) candidate size instead of
                    // quietly delivering this one at half the rate.
                    Protocol.MIRROR_PROFILE_SMOOTH ->
                        if (video.areSizeAndRateSupported(width, height, 60.0)) 60 else continue

                    // Steady and readable. 30 is the rate this encoder holds at
                    // full height without the cadence wandering.
                    Protocol.MIRROR_PROFILE_SHARP ->
                        if (video.areSizeAndRateSupported(width, height, 30.0)) 30 else continue

                    // Ask the codec what it can actually do at this size rather
                    // than naming a rate. It answers somewhere near 36-52 here,
                    // and the tablet reports the result so nothing has to
                    // promise a number it cannot hold.
                    else -> {
                        val achievable = try {
                            video.getAchievableFrameRatesFor(width, height)?.upper?.toInt()
                        } catch (_: Exception) { null }
                        val supported = try {
                            video.getSupportedFrameRatesFor(width, height)?.upper?.toInt()
                        } catch (_: Exception) { null }
                        val best = achievable ?: supported ?: continue
                        if (best < 24) continue else minOf(best, 60)
                    }
                }
                val mbFrame = ((width + 15) / 16) * ((height + 15) / 16)
                val mbSecond = mbFrame * fps
                val supported = caps.profileLevels.toList()
                var chosenProfile = 0
                var chosenLevel = 0
                for (profile in profiles) {
                    // profileLevels advertises the MAXIMUM level per profile, not an
                    // enumeration - Huawei reports High/5.1 only, so asking whether
                    // the list "contains" 3.1 rejected an encoder that does 3.1 fine.
                    // AVC level constants increase monotonically, so <= max is the test.
                    val maxLevel = supported.filter { it.profile == profile }
                        .maxOfOrNull { it.level } ?: continue
                    val fit = levelLimits.firstOrNull {
                        it.maxFrameMbs >= mbFrame && it.maxMbsPerSecond >= mbSecond && it.value <= maxLevel
                    }
                    if (fit != null) {
                        chosenProfile = profile
                        chosenLevel = fit.value
                        break
                    }
                }
                if (chosenLevel == 0) continue
                // Bitrate scales with pixels and fps. ~0.10 bits/pixel/frame:
                //   1280x800@60  -> ~6 Mbit  (clamped up to 10 Mbit floor)
                //   1920x1200@60 -> ~14 Mbit
                //   2456x1600@60 -> ~24 Mbit
                // CBR, GOP=1s, KEY_REPEAT_PREVIOUS_FRAME_AFTER, max-fps-to-encoder
                // kept as-is. Clamp to a 10 Mbit floor and the codec's bitrate range.
                val floor = 10_000_000
                val targetBitrate = (width.toLong() * height * fps * 0.10).toInt()
                val bitrate = targetBitrate.coerceIn(
                    maxOf(floor, video.bitrateRange.lower),
                    video.bitrateRange.upper,
                )
                return EncoderChoice(info.name, width, height, fps, bitrate, chosenProfile, chosenLevel)
            }
        }
        return null
    }
}
