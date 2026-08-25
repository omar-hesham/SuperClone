package com.superclone.client

import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PixelFormat
import android.graphics.PorterDuff
import android.graphics.PorterDuffXfermode
import android.graphics.RectF
import android.os.SystemClock
import android.provider.Settings
import android.util.Log
import android.view.SurfaceView
import androidx.graphics.lowlatency.CanvasFrontBufferedRenderer
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit

/**
 * Low-latency local ink, rendered straight into the display's front buffer.
 *
 * A regular View pays two hidden taxes between "MotionEvent arrived" and
 * "photons left the screen": it waits for the next Choreographer vsync, then
 * its output queues behind SurfaceFlinger's triple-buffer chain. Measured on
 * paper that is 30-50ms - which is exactly the trailing dot Omar saw under
 * the pen tip, and why no amount of making our draw code faster fixed it.
 * This class removes both taxes with androidx.graphics' front-buffered
 * rendering: each piece is written into the buffer the panel is scanning out
 * RIGHT NOW, the same trick native stylus apps use.
 *
 * Model: ONE persistent front surface holding the young stroke at full
 * opacity, eroded continuously by time-scaled Porter-Duff DST_OUT passes.
 * Decay is exponential ([decayMs] half-life-ish) rather than the old
 * hold-then-fade, because a shared surface cannot age pixels individually -
 * and the curve lands in the same perceptual place: solid while the round
 * trip completes, gone shortly after the real ink takes over.
 *
 * Threading: every mutation of renderer-side state happens inside the render
 * callbacks (single render thread). The UI thread only submits immutable
 * [Op]s - including [Op.Tick], posted by a small executor so erosion keeps
 * running to zero after the pen lifts, then cancels the layer entirely.
 */
class InkFrontBuffer(private val inkSurface: SurfaceView) : LocalInk {

    companion object {
        const val TAG = "SuperClone_InkFB"
        // Time constant of the exponential decay: how long the local trail
        // survives after each pixel lands. SHORT is deliberate - the real
        // Fresco ink arrives one network round trip behind the tip, and if
        // the local trail lingers it reads as a second, chasing line. Let it
        // die fast and the arriving real ink becomes THE line.
        // Tunable live, no rebuild:
        //   adb shell settings put global superclone_ink_decay_ms 60
        const val DEFAULT_DECAY_MS = 70.0
        // Prediction lead time and its cap. Tunable live:
        //   adb shell settings put global superclone_predict_ms 30
        //   adb shell settings put global superclone_max_lead_px 48
        const val DEFAULT_PREDICT_MS = 30f
        const val DEFAULT_MAX_LEAD_PX = 48f
        const val CURSOR_RADIUS = 10f
        private const val PAD = 8f
    }

    // Live-tunable copies, re-read at every pen-down so an adb settings put
    // applies on the very next stroke - A/B on hardware without a rebuild.
    private var decayMs = DEFAULT_DECAY_MS
    private var predictMs = DEFAULT_PREDICT_MS
    // Local stroke width = base + scale * pressure^gamma.
    //
    // gamma 1.0 is the linear curve Omar tuned and signed off on; the quadratic
    // curve that arrived with the front-buffer work made light pressure ~36%
    // thinner (0.3 pressure: 3.3px -> 2.1px), which reads as the pen losing
    // sensitivity even though the wire pressure is untouched and Fresco's own
    // ink never changed. Live-tunable so this is a preference, not a rebuild:
    //   adb shell settings put global superclone_ink_gamma 1.0
    //   adb shell settings put global superclone_ink_scale 6.0
    private var inkGamma = 1.0f
    private var inkScale = 6.0f
    private var inkBase = 1.5f
    private var maxLeadPx = DEFAULT_MAX_LEAD_PX

    private fun readTuning() {
        try {
            val cr = inkSurface.context.contentResolver
            // Settings.Global has no Double accessor; decay travels as Float.
            decayMs = Settings.Global.getFloat(cr, "superclone_ink_decay_ms",
                DEFAULT_DECAY_MS.toFloat()).toDouble()
            predictMs = Settings.Global.getFloat(cr, "superclone_predict_ms", DEFAULT_PREDICT_MS)
            inkGamma = Settings.Global.getFloat(cr, "superclone_ink_gamma", 1.0f)
            inkScale = Settings.Global.getFloat(cr, "superclone_ink_scale", 6.0f)
            inkBase  = Settings.Global.getFloat(cr, "superclone_ink_base", 1.5f)
            maxLeadPx = Settings.Global.getFloat(cr, "superclone_max_lead_px", DEFAULT_MAX_LEAD_PX)
        } catch (_: Exception) {
            // Settings not available; compiled-in defaults are safe answers.
        }
    }

    /** Immutable work items; produced on the UI thread, consumed serialized on the render thread. */
    private sealed interface Op
    private class Piece(val path: Path, val width: Float,
                        val l: Float, val t: Float, val r: Float, val b: Float,
                        val eventUptimeMs: Long, val leadPx: Float) : Op
    private class Hover(val x: Float, val y: Float) : Op
    private class HoverExit(val x: Float, val y: Float) : Op
    private class Tick(val now: Long) : Op

    private val renderer: CanvasFrontBufferedRenderer<Op>

    // --- render-thread-only state ---
    private val union = RectF()          // inked region still worth eroding
    private var lastErodeAtMs = 0L
    private var lastPieceAtMs = 0L
    private var cursorX = Float.MIN_VALUE
    private var cursorY = 0f

    private val inkPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
        color = Color.rgb(20, 20, 20)
    }
    private val haloPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
        color = Color.rgb(245, 245, 245)
    }
    private val cursorPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f
        color = Color.argb(150, 255, 255, 255)
    }
    private val clearPaint = Paint().apply { xfermode = PorterDuffXfermode(PorterDuff.Mode.CLEAR) }
    private val fadePaint = Paint().apply { xfermode = PorterDuffXfermode(PorterDuff.Mode.DST_OUT) }

    private val tickExecutor = Executors.newSingleThreadScheduledExecutor { r ->
        Thread(r, "scln-ink-tick").apply { isDaemon = true }
    }
    private var tickFuture: ScheduledFuture<*>? = null

    @Volatile override var inkEnabled = true

    init {
        // The ink layer is the latency-critical one; vote it up too. Both
        // surfaces voting is how the scheduler sees a consistent request.
        inkSurface.holder.addCallback(object : android.view.SurfaceHolder.Callback {
            override fun surfaceCreated(h: android.view.SurfaceHolder) {
                if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.R) {
                    runCatching {
                        h.surface?.takeIf { it.isValid }?.setFrameRate(
                            120f,
                            android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT,
                            android.view.Surface.CHANGE_FRAME_RATE_ALWAYS,
                        )
                    }
                }
            }
            override fun surfaceChanged(h: android.view.SurfaceHolder, f: Int, w: Int, ht: Int) {}
            override fun surfaceDestroyed(h: android.view.SurfaceHolder) {}
        })
        inkSurface.setZOrderOnTop(true)
        inkSurface.holder.setFormat(PixelFormat.TRANSLUCENT)
        // Local reference so the callbacks below can reach the renderer even
        // while the field itself is still being initialized.
        val r = CanvasFrontBufferedRenderer(inkSurface, object : CanvasFrontBufferedRenderer.Callback<Op> {
            override fun onDrawFrontBufferedLayer(canvas: Canvas, bufferWidth: Int, bufferHeight: Int, param: Op) {
                val now = SystemClock.uptimeMillis()
                when (param) {
                    is Piece -> {
                        erode(canvas, now)
                        // Two passes: light halo inside a dark core reads on
                        // any canvas - white-on-white was invisible, and
                        // Fresco's canvas is exactly that.
                        canvas.drawPath(param.path, haloPaint.also { it.strokeWidth = param.width + 3f })
                        canvas.drawPath(param.path, inkPaint.also { it.strokeWidth = param.width })
                        if (union.isEmpty) union.set(param.l, param.t, param.r, param.b)
                        else union.union(param.l, param.t, param.r, param.b)
                        lastPieceAtMs = now
                        latencyNs += now - param.eventUptimeMs
                        leadSum += param.leadPx
                        if (++latencyCount >= 60) {
                            Log.i(TAG, "event->frontbuffer ${latencyNs / latencyCount / 1000}us avg, " +
                                       "lead ${leadSum / latencyCount}px avg over $latencyCount pieces")
                            latencyCount = 0; latencyNs = 0; leadSum = 0f
                        }
                    }
                    is Hover -> {
                        eraseCursor(canvas)
                        cursorX = param.x; cursorY = param.y
                        canvas.drawCircle(param.x, param.y, CURSOR_RADIUS, cursorPaint)
                    }
                    is HoverExit -> {
                        eraseCursor(canvas)
                        cursorX = Float.MIN_VALUE
                    }
                    is Tick -> {
                        // Erode only. The quiet-time wipe lives in the tick
                        // runnable itself - calling back into the renderer
                        // from inside its own callback is re-entrancy we do
                        // not need.
                        erode(canvas, now)
                    }
                }
            }

            override fun onDrawMultiBufferedLayer(canvas: Canvas, bufferWidth: Int, bufferHeight: Int, params: Collection<Op>) {
                // We never commit(); required override stays empty and transparent.
                canvas.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR)
            }
        })
        renderer = r
    }

    val isValid: Boolean get() = renderer.isValid()

    // --- UI thread API ---
    // Stroke continuity and PREDICTION live here, UI-thread-only; the render
    // thread only ever sees complete pieces.

    private var uiLastActivityAt = 0L   // last onMove/onHover, for the quiet timer

    // The digitizer reports where the pen IS; those pixels reach the eye one
    // digitizer-to-glass round trip later no matter how fast we draw - that
    // residue is what still read as "the dot runs behind the tip" once the
    // front buffer removed every software delay. Native stylus apps close the
    // gap by drawing AHEAD: extrapolate the trajectory by the latency budget
    // and put the line there instead. On ACTION_UP we snap back to the true
    // final position, so a stroke never ends in front of the pen.
    private var tipX = 0f      // last drawn endpoint (may be ahead of the pen)
    private var tipY = 0f
    private var prevX = 0f     // previous RAW event position
    private var prevY = 0f
    private var prevT = 0L
    private var velX = 0f      // px/ms, EMA-smoothed across events
    private var velY = 0f

    override fun onDown(x: Float, y: Float, pressure: Float) {
        if (!inkEnabled || !renderer.isValid()) return
        readTuning()
        val now = SystemClock.uptimeMillis()
        tipX = x; tipY = y
        prevX = x; prevY = y; prevT = now
        velX = 0f; velY = 0f
        uiLastActivityAt = now
        drawing = true
        ensureTicks()
    }

    override fun onMove(x: Float, y: Float, pressure: Float) {
        if (!inkEnabled || !renderer.isValid()) return
        val now = SystemClock.uptimeMillis()
        uiLastActivityAt = now

        val dt = now - prevT
        if (dt > 0 && dt < 100) {
            val ivx = (x - prevX) / dt
            val ivy = (y - prevY) / dt
            velX += (ivx - velX) * 0.5f
            velY += (ivy - velY) * 0.5f
        }
        prevX = x; prevY = y; prevT = now

        // Extrapolate, capped so a fling cannot throw the line away.
        var leadX = velX * predictMs
        var leadY = velY * predictMs
        val leadLen = Math.hypot(leadX.toDouble(), leadY.toDouble())
        if (leadLen > maxLeadPx) {
            val s = (maxLeadPx / leadLen).toFloat()
            leadX *= s; leadY *= s
        }
        val px = x + leadX.toFloat()
        val py = y + leadY.toFloat()

        val path = Path().apply {
            moveTo(tipX, tipY)
            quadTo(tipX, tipY, (tipX + px) / 2f, (tipY + py) / 2f)
            lineTo(px, py)
        }
        val width = strokeWidth(pressure)
        val half = width / 2f + 3f + PAD
        renderer.renderFrontBufferedLayer(
            Piece(path, width,
                  minOf(tipX, px) - half, minOf(tipY, py) - half,
                  maxOf(tipX, px) + half, maxOf(tipY, py) + half,
                  now,
                  Math.hypot(leadX.toDouble(), leadY.toDouble()).toFloat()))
        tipX = px; tipY = py
        ensureTicks()
    }

    /** Local preview width. Never touches what the wire carries to Fresco. */
    private fun strokeWidth(pressure: Float): Float {
        val p = pressure.coerceIn(0f, 1f)
        val shaped = if (inkGamma == 1.0f) p else Math.pow(p.toDouble(), inkGamma.toDouble()).toFloat()
        return inkBase + shaped * inkScale
    }

    override fun onUp(x: Float, y: Float, pressure: Float) {
        // Snap the drawn stroke back onto the real ending point.
        if (renderer.isValid()) {
            val dx = x - tipX; val dy = y - tipY
            if (dx * dx + dy * dy > 1f) {
                val path = Path().apply { moveTo(tipX, tipY); lineTo(x, y) }
                val width = strokeWidth(pressure)
                val half = width / 2f + 3f + PAD
                renderer.renderFrontBufferedLayer(
                    Piece(path, width,
                          minOf(tipX, x) - half, minOf(tipY, y) - half,
                          maxOf(tipX, x) + half, maxOf(tipY, y) + half,
                          SystemClock.uptimeMillis(), 0f))
            }
        }
        tipX = x; tipY = y
        velX = 0f; velY = 0f
        drawing = false
    }

    override fun onHover(x: Float, y: Float) {
        if (!inkEnabled || !renderer.isValid()) return
        uiLastActivityAt = SystemClock.uptimeMillis()
        renderer.renderFrontBufferedLayer(Hover(x, y))
        ensureTicks()
    }

    override fun onHoverExit() {
        if (!renderer.isValid()) return
        renderer.renderFrontBufferedLayer(Hover(cursorSafeX(), cursorSafeY()))
        ensureTicks()
    }

    private fun cursorSafeX() = if (cursorX == Float.MIN_VALUE) -1000f else cursorX
    private fun cursorSafeY() = if (cursorX == Float.MIN_VALUE) -1000f else cursorY

    fun release() {
        stopTicks()
        tickExecutor.shutdownNow()
        renderer.release(/* cancelPending= */ true)
    }

    // --- internals (render thread unless noted) ---

    @Volatile private var drawing = false
    private var latencyNs = 0L
    private var latencyCount = 0
    private var leadSum = 0f

    /** Erodes everything currently on the layer by the elapsed fraction. */
    private fun erode(canvas: Canvas, now: Long) {
        if (union.isEmpty) return
        val dt = now - lastErodeAtMs
        if (dt <= 0) return
        lastErodeAtMs = now
        // Exponential decay, integrated over however long this gap was, so
        // the fade rate is identical at 240Hz events and 60Hz ticks.
        val fraction = 1.0 - Math.exp(-dt / decayMs)
        val alpha = (255.0 * fraction).toInt().coerceIn(0, 255)
        if (alpha == 0) return
        fadePaint.alpha = alpha
        canvas.save()
        canvas.clipRect(union.left - 2f, union.top - 2f, union.right + 2f, union.bottom + 2f)
        canvas.drawPaint(fadePaint)
        canvas.restore()
        // Shrink bookkeeping: once everything has decayed below visibility
        // the region empties out via the quiet-timer reset above.
        if (!drawing && now - lastPieceAtMs > decayMs * 4) union.setEmpty()
    }

    private fun eraseCursor(canvas: Canvas) {
        if (cursorX == Float.MIN_VALUE) return
        val r = CURSOR_RADIUS + 3f
        canvas.drawRect(cursorX - r, cursorY - r, cursorX + r, cursorY + r, clearPaint)
    }

    /** UI thread: keep one tick alive while anything can still change. */
    private fun ensureTicks() {
        if (tickFuture?.isDone == false) return
        tickFuture = tickExecutor.scheduleAtFixedRate({
            try {
                val now = SystemClock.uptimeMillis()
                renderer.renderFrontBufferedLayer(Tick(now))
                if (!drawing && now - uiLastActivityAt > decayMs * 5) {
                    // Long quiet and pen up: whatever remains is under ~1%
                    // alpha. Wipe the surface (keeps the layer alive for the
                    // next stroke) and stop paying for ticks.
                    renderer.clear()
                    stopTicks()
                }
            } catch (e: Exception) {
                Log.w(TAG, "tick failed: ${e.message}")
            }
        }, 8, 8, TimeUnit.MILLISECONDS)
    }

    /** Render thread: called once the layer is empty for good. */
    private fun stopTicks() {
        tickFuture?.cancel(false)
        tickFuture = null
    }
}
