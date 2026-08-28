package com.superclone.client

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PorterDuff
import android.graphics.PorterDuffXfermode
import android.graphics.Rect
import android.os.SystemClock
import android.util.Log
import android.view.View

/**
 * Zero-latency pen feedback drawn locally on the tablet.
 *
 * The ink the user is really making arrives as VIDEO, a full capture-encode-
 * send-decode round trip behind the pen tip - which reads as the nib "moving
 * after you move". This overlay draws the stroke the instant the MotionEvent
 * arrives, lets each piece live [HOLD_MS] at full opacity, then dissolves it
 * over [FADE_MS] - by which point the real, correctly-brushed ink has arrived
 * underneath.
 *
 * ARCHITECTURE - two scratch bitmaps, never a replay of geometry. Two earlier
 * attempts kept stroke PATHS alive (a deque of sub-paths, then one
 * unbounded accumulating Path) and both choked the UI thread hard enough to
 * read as a dropped connection, because path count grows with sample rate and
 * every frame redrew all of it. Here:
 *
 *   fresh   - ink younger than HOLD_MS, painted at full opacity
 *   fading  - expired ink composited into one shared surface and eroded a
 *             fixed step per animation frame (Porter-Duff DST_OUT)
 *
 * Expiry is TIME-driven, not pen-event-driven, and it must keep running while
 * the pen is down: a long continuous stroke has to shed its tail, or the
 * local line piles up on top of the real video ink arriving behind it and
 * the user sees two parallel strokes. Cost per frame is bounded by the inked
 * REGION, not by stroke history: blits and erosion are clipped to tracked
 * bounds, so the numbers stay flat whether the stroke is 10px or 10 minutes.
 */
class InkOverlay(context: Context) : View(context), LocalInk {

    private companion object {
        const val HOLD_MS = 90L           // full opacity while the round trip is in flight
        const val FADE_MS = 200L          // dissolution window once expired
        const val CURSOR_RADIUS = 10f     // hover crosshair size, px
        // Per-frame erosion strength. DST_OUT multiplies existing alpha by
        // (1 - 56/255); at ~60fps that reaches ~5% after 12 frames (~200ms).
        const val FADE_STEP_ALPHA = 56
        // Slack around tracked ink bounds: stroke half-widths plus room for
        // anti-aliased edges the erosion must also reach.
        const val BOUNDS_PAD = 14f
        const val TAG = "SuperClone_Ink"
    }

    private var freshBmp: Bitmap? = null
    private var freshCvs: Canvas? = null
    private var fadingBmp: Bitmap? = null
    private var fadingCvs: Canvas? = null

    // Inked regions per layer, in view coordinates. Empty = layer unused;
    // everything drawn this frame is clipped to them.
    private val freshBounds = Rect()
    private val fadingBounds = Rect()
    private var freshHasInk = false
    private var freshBornAt = 0L      // when the oldest surviving fresh piece landed
    private var lastRotateAt = 0L     // when ink last joined the fading layer

    private var lastX = 0f
    private var lastY = 0f

    // Two passes, and the reason is not decoration. A single white stroke was
    // invisible on Fresco's white canvas, which is exactly where Omar draws -
    // so the local line, the one thing that makes the pen feel instant, could
    // not be seen at all. A dark core inside a light halo reads on any canvas.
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
    // Source alpha is what matters; DST_OUT keeps destination scaled by
    // (1 - srcAlpha). Applied clipped to the fading bounds each frame.
    private val fadePaint = Paint().apply {
        alpha = FADE_STEP_ALPHA
        xfermode = PorterDuffXfermode(PorterDuff.Mode.DST_OUT)
    }

    @Volatile private var hoverX = -1f
    @Volatile private var hoverY = -1f
    @Volatile override var inkEnabled = true   // not "enabled": View already owns that name

    private var drawCount = 0
    private var drawNs = 0L

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        if (w <= 0 || h <= 0) return
        // Recreate both surfaces; any ink on screen at a resize is lost, which
        // is fine - a resize means the video surface is relaid out anyway.
        fun layer(): Pair<Bitmap, Canvas> {
            val b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
            return b to Canvas(b)
        }
        // Hand the old surfaces back before replacing them. At this panel's size
        // each ARGB_8888 layer is around fifteen megabytes, and a rotation
        // replaces both - waiting for the collector to notice that is how a
        // couple of rotations turn into a stall or an allocation failure.
        val oldFresh = freshBmp
        val oldFading = fadingBmp

        val (fb, fc) = layer(); freshBmp = fb; freshCvs = fc
        val (db, dc) = layer(); fadingBmp = db; fadingCvs = dc

        oldFresh?.recycle()
        oldFading?.recycle()
        freshBounds.setEmpty(); fadingBounds.setEmpty()
        freshHasInk = false
    }

    override fun onDown(x: Float, y: Float, pressure: Float) {
        if (!inkEnabled) return
        lastX = x; lastY = y
        hoverX = x; hoverY = y
        invalidate()
    }

    override fun onMove(x: Float, y: Float, pressure: Float) {
        if (!inkEnabled) return
        val cvs = freshCvs ?: return
        val now = SystemClock.uptimeMillis()
        rotateIfDue(now)

        // Only the NEW piece is ever drawn. Quad midpoint smoothing matches
        // what the old per-segment version did, so the line looks the same.
        val piece = Path().apply {
            moveTo(lastX, lastY)
            quadTo(lastX, lastY, (x + lastX) / 2f, (y + lastY) / 2f)
            lineTo(x, y)
        }
        val width = 1.2f + pressure * pressure * 10f
        cvs.drawPath(piece, haloPaint.also { it.strokeWidth = width + 3f })
        cvs.drawPath(piece, inkPaint.also { it.strokeWidth = width })

        val half = width / 2f + 3f + BOUNDS_PAD
        grow(freshBounds, lastX, lastY, x, y, half)

        lastX = x; lastY = y
        hoverX = x; hoverY = y
        if (!freshHasInk) {
            freshHasInk = true
            freshBornAt = now
        }
        invalidate()
    }

    override fun onUp(x: Float, y: Float, pressure: Float) {
        // Nothing to do beyond a repaint: expiry is time-driven and onDraw
        // keeps scheduling animation frames until every layer is spent.
        // (Coordinates unused here - only the front-buffer implementation
        // snaps its predicted tip back to the real ending point.)
        invalidate()
    }

    override fun onHover(x: Float, y: Float) {
        if (!inkEnabled) return
        hoverX = x; hoverY = y
        invalidate()
    }

    override fun onHoverExit() {
        hoverX = -1f; hoverY = -1f
        invalidate()
    }

    /** Composites expired fresh ink into the shared dissolving layer. */
    private fun rotateIfDue(now: Long) {
        val fb = freshBmp ?: return
        val fc = fadingCvs ?: return
        if (!freshHasInk || now - freshBornAt < HOLD_MS || freshBounds.isEmpty) return

        fc.drawBitmap(fb, freshBounds, freshBounds, null)
        if (fadingBounds.isEmpty) {
            fadingBounds.set(freshBounds)
            lastRotateAt = now
        } else {
            fadingBounds.union(freshBounds)
        }
        fb.eraseColor(Color.TRANSPARENT)
        freshBounds.setEmpty()
        freshHasInk = false
        freshBornAt = now
    }

    private fun grow(r: Rect, x0: Float, y0: Float, x1: Float, y1: Float, half: Float) {
        val l = (minOf(x0, x1) - half).toInt() - 1
        val t = (minOf(y0, y1) - half).toInt() - 1
        val ri = (maxOf(x0, x1) + half).toInt() + 2
        val b = (maxOf(y0, y1) + half).toInt() + 2
        if (r.isEmpty) r.set(l, t, ri, b) else r.union(l, t, ri, b)
    }

    override fun onDraw(canvas: Canvas) {
        val t0 = System.nanoTime()
        val now = SystemClock.uptimeMillis()

        // Expiry runs here as well as on input, so ink held motionless (a dot,
        // a stalled stroke) still fades on schedule with no further events.
        rotateIfDue(now)

        val fb = freshBmp
        if (fb != null && !freshBounds.isEmpty) {
            // src == dst rectangle: copy exactly the inked region.
            canvas.drawBitmap(fb, freshBounds, freshBounds, null)
        }

        val db = fadingBmp
        if (db != null && !fadingBounds.isEmpty) {
            val fc = fadingCvs
            if (fc != null) {
                fc.save()
                fc.clipRect(fadingBounds)
                fc.drawPaint(fadePaint)
                fc.restore()
            }
            canvas.drawBitmap(db, fadingBounds, fadingBounds, null)
            if (now - lastRotateAt >= FADE_MS + 100) {
                // Nothing joined for a full fade window: whatever survives is
                // under ~5% alpha. Clearing stops the animation loop.
                db.eraseColor(Color.TRANSPARENT)
                fadingBounds.setEmpty()
            }
        }

        if (hoverX >= 0f) {
            canvas.drawCircle(hoverX, hoverY, CURSOR_RADIUS, cursorPaint)
        }

        // Self-driving repaint while anything is alive - this is what carries
        // the fade to completion after the pen has left the glass.
        if (freshHasInk || !fadingBounds.isEmpty) postInvalidateOnAnimation()

        drawNs += System.nanoTime() - t0
        if (++drawCount >= 180) {
            Log.i(TAG, "overlay draw ${drawNs / drawCount / 1000}us avg over $drawCount frames")
            drawCount = 0
            drawNs = 0
        }
    }
}
