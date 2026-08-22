package com.superclone.client

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.util.Log
import android.view.Surface
import java.nio.ByteBuffer

class VideoDecoder(private val surface: Surface, private val width: Int, private val height: Int) {
    private val tag = "SuperClone_Decoder"
    private var decoder: MediaCodec? = null
    private var isConfigured = false
    private var seenKeyframe = false

    fun start() {
        try {
            val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height)
            // Without this, a 2200x1440 IDR can exceed the heuristic default input
            // buffer size: put() throws AFTER dequeue, the index leaks, and after a
            // few keyframes every input buffer is gone - permanent black screen.
            format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4 * 1024 * 1024)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                try {
                    format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                } catch (_: Exception) {
                }
            }
            decoder = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
            decoder?.configure(format, surface, null, 0)
            decoder?.start()
            isConfigured = true
            seenKeyframe = false
            Log.d(tag, "Decoder started for $width x $height")
        } catch (e: Exception) {
            Log.e(tag, "Failed to start decoder: ${e.message}")
            isConfigured = false
        }
    }

    /**
     * Feed one Annex-B access unit. isConfig marks a frame that begins with
     * SPS/PPS and contains an IDR - the server sends one at every (re)connect;
     * everything before the first such frame is undecodable and dropped.
     */
    fun decodeFrame(accessUnit: ByteArray, isConfig: Boolean) {
        val codec = decoder ?: return
        if (!isConfigured) return

        if (!seenKeyframe) {
            if (!isConfig) return // drop-until-keyframe
            seenKeyframe = true
        }

        try {
            val inIndex = codec.dequeueInputBuffer(10_000)
            if (inIndex >= 0) {
                val buffer: ByteBuffer? = codec.getInputBuffer(inIndex)
                buffer?.clear()
                if (buffer == null || buffer.remaining() < accessUnit.size) {
                    // Return the index (empty) instead of leaking it, drop the frame.
                    Log.w(tag, "Access unit ${accessUnit.size}B exceeds input buffer - dropped")
                    codec.queueInputBuffer(inIndex, 0, 0, 0, 0)
                } else {
                    buffer.put(accessUnit)
                    val ptsUs = System.nanoTime() / 1000
                    codec.queueInputBuffer(inIndex, 0, accessUnit.size, ptsUs, 0)
                }
            }

            val info = MediaCodec.BufferInfo()
            var outIndex = codec.dequeueOutputBuffer(info, 10_000)
            while (outIndex >= 0) {
                codec.releaseOutputBuffer(outIndex, true)
                outIndex = codec.dequeueOutputBuffer(info, 0)
            }
        } catch (e: Exception) {
            Log.e(tag, "Error decoding frame: ${e.message}")
        }
    }

    fun stop() {
        isConfigured = false
        try {
            decoder?.stop()
            decoder?.release()
        } catch (e: Exception) {
            Log.e(tag, "Error releasing decoder: ${e.message}")
        }
        decoder = null
    }
}
