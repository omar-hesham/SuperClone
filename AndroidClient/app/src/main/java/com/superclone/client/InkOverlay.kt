package com.superclone.client

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.os.SystemClock
import android.view.View

/**
 * Zero-latency pen feedback drawn locally on the tablet.
 *
 * The ink the user is really making arrives as VIDEO, a full capture-encode-
 * send-decode round trip behind the pen tip - which reads as the nib "moving
 * after you move" and as an apparent offset while the hand is in motion. The
 * measured coordinate mapping is exact to 1-2px, so the gap is purely time.
 *
 * This overlay draws the stroke the instant the MotionEvent arrives, then
 * fades it out over [FADE_MS] - by which point the real, correctly-brushed ink
 * has arrived in the video underneath. The user's eye tracks the local line;
 * the document is still authored entirely by Fresco on the PC.
 */
class InkOverlay(context: Context) : View(context) {

    private companion object {
        const val FADE_MS = 260L          // how long a local segment survives
        const val CURSOR_RADIUS = 10f     // hover crosshair size, px
    }

    private class Segment(val path: Path, val bornAt: Long, val width: Float)

    private val segments = ArrayDeque<Segment>()
    private var current: Path? = null
    private var lastX = 0f
    private var lastY = 0f

    private val inkPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
        color = Color.WHITE
    }
    private val cursorPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f
        color = Color.argb(150, 255, 255, 255)
    }

    @Volatile private var hoverX = -1f
    @Volatile private var hoverY = -1f
    @Volatile var inkEnabled = true   // not "enabled": View already owns that name

    fun onDown(x: Float, y: Float, pressure: Float) {
        if (!inkEnabled) return
        current = Path().apply { moveTo(x, y) }
        lastX = x; lastY = y
        hoverX = x; hoverY = y
        invalidate()
    }

    fun onMove(x: Float, y: Float, pressure: Float) {
        if (!inkEnabled) return
        val path = current ?: Path().also { it.moveTo(x, y); current = it }
        // Quadratic smoothing between samples so the local line does not look
        // more angular than the one Fresco will draw.
        path.quadTo(lastX, lastY, (x + lastX) / 2f, (y + lastY) / 2f)
        lastX = x; lastY = y
        hoverX = x; hoverY = y
        // Snapshot the segment so each piece can fade on its own schedule.
        segments.addLast(Segment(Path(path), SystemClock.uptimeMillis(),
                                 1.5f + pressure * 6f))
        if (segments.size > 240) segments.removeFirst()
        invalidate()
    }

    fun onUp() {
        current = null
        invalidate()
    }

    fun onHover(x: Float, y: Float) {
        if (!inkEnabled) return
        hoverX = x; hoverY = y
        invalidate()
    }

    fun onHoverExit() {
        hoverX = -1f; hoverY = -1f
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        val now = SystemClock.uptimeMillis()
        var needsMore = false

        while (segments.isNotEmpty() && now - segments.first().bornAt > FADE_MS) {
            segments.removeFirst()
        }
        for (seg in segments) {
            val age = (now - seg.bornAt).toFloat() / FADE_MS
            // Hold full opacity briefly, then fade - the real ink is arriving.
            val alpha = ((1f - age) * 255f).toInt().coerceIn(0, 255)
            inkPaint.alpha = alpha
            inkPaint.strokeWidth = seg.width
            canvas.drawPath(seg.path, inkPaint)
            needsMore = true
        }

        if (hoverX >= 0f) {
            canvas.drawCircle(hoverX, hoverY, CURSOR_RADIUS, cursorPaint)
        }
        if (needsMore) postInvalidateOnAnimation()
    }
}
