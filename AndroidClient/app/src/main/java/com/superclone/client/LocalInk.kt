package com.superclone.client

/**
 * The local pen-feedback contract. Two implementations:
 *   InkOverlay     - classic View path (fallback, and pre-API-29 devices)
 *   InkFrontBuffer - androidx front-buffered rendering, lowest latency
 * Identical signatures so MainActivity neither knows nor cares which is live.
 */
interface LocalInk {
    var inkEnabled: Boolean
    fun onDown(x: Float, y: Float, pressure: Float)
    fun onMove(x: Float, y: Float, pressure: Float)
    fun onUp(x: Float, y: Float, pressure: Float)
    fun onHover(x: Float, y: Float)
    fun onHoverExit()
}
