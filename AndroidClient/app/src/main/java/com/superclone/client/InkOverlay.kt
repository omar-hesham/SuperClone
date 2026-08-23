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
        const val HOLD_MS = 90L           // full opacity while the round trip is in flight
        const val FADE_MS = 200L          // then fade, by which point the real ink is here
        const val CURSOR_RADIUS = 10f     // hover crosshair size, px
    }

    private class Segment(val path: Path, val bornAt: Long, val width: Float)

    private val segments = ArrayDeque<Segment>()
    private var current: Path? = null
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
        // Only the NEW piece goes in the deque. Storing the whole stroke each
        // time made every sample redraw every earlier sample, so a long stroke
        // got quadratically more expensive right when the pen was moving fastest.
        val piece = Path().apply {
            moveTo(lastX, lastY)
            quadTo(lastX, lastY, (x + lastX) / 2f, (y + lastY) / 2f)
            lineTo(x, y)
        }
        lastX = x; lastY = y
        hoverX = x; hoverY = y
        segments.addLast(Segment(piece, SystemClock.uptimeMillis(),
                                 1.5f + pressure * 6f))
        if (segments.size > 600) segments.removeFirst()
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

        while (segments.isNotEmpty() && now - segments.first().bornAt > HOLD_MS + FADE_MS) {
            segments.removeFirst()
        }
        for (seg in segments) {
            // Hold full opacity while the round trip is still in flight, THEN
            // fade. Fading from the first millisecond made the line faint at
            // exactly the moment it was the only feedback the user had.
            val elapsed = now - seg.bornAt
            val alpha = if (elapsed <= HOLD_MS) 255
                        else (255f * (1f - (elapsed - HOLD_MS).toFloat() / FADE_MS)).toInt()
            val a = alpha.coerceIn(0, 255)
            haloPaint.alpha = a
            haloPaint.strokeWidth = seg.width + 3f
            canvas.drawPath(seg.path, haloPaint)
            inkPaint.alpha = a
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
