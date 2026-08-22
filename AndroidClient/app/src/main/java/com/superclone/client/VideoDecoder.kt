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
        // Vendor codecs (Huawei included) can reject optional keys at configure
        // time, so walk a ladder from full-featured to bare. A failed configure
        // can poison the codec instance - recreate it per attempt.
        for (attempt in 0..2) {
            try {
                val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height)
                if (attempt <= 1) {
                    // Oversized IDRs overflow heuristic input buffers and leak
                    // the dequeued index - a permanent black screen.
                    format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024)
                    // Realtime priority + high operating rate discourage the
                    // codec from buffering frames it could render now.
                    format.setInteger(MediaFormat.KEY_PRIORITY, 0)
                    format.setInteger(MediaFormat.KEY_OPERATING_RATE, 120)
                }
                if (attempt == 0 && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                }
                val codec = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
                try {
                    codec.configure(format, surface, null, 0)
                    codec.start()
                } catch (e: Exception) {
                    try { codec.release() } catch (_: Exception) {}
                    throw e
                }
                decoder = codec
                isConfigured = true
                seenKeyframe = false
                Log.d(tag, "Decoder started for $width x $height (attempt $attempt)")
                return
            } catch (e: Exception) {
                Log.w(tag, "Decoder configure attempt $attempt failed: ${e.message}")
            }
        }
        Log.e(tag, "Failed to start decoder after all attempts")
        isConfigured = false
    }

    /**
     * Feed one Annex-B access unit. isConfig marks a frame that begins with
     * SPS/PPS and contains an IDR - the server sends one at every (re)connect;
     * everything before the first such frame is undecodable and dropped.
     */
    // Rolling decode-cost measurement: this is the only stage left that can
    // hold a frame, now that the server reports sub-millisecond encode+send.
    private var statCount = 0
    private var statDecodeNs = 0L
    private var statInWaitNs = 0L

    fun decodeFrame(accessUnit: ByteArray, isConfig: Boolean) {
        val codec = decoder ?: return
        if (!isConfigured) return
        val tStart = System.nanoTime()

        if (!seenKeyframe) {
            if (!isConfig) return // drop-until-keyframe
            seenKeyframe = true
        }

        try {
            val tIn0 = System.nanoTime()
            val inIndex = codec.dequeueInputBuffer(10_000)
            statInWaitNs += System.nanoTime() - tIn0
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

            // Render only the NEWEST ready frame: submitting a backlog to the
            // Surface makes SurfaceFlinger queue stale images and adds a frame
            // of visible lag per backlogged buffer. Older ones are dropped
            // (render=false) - they are already decoded, so dropping them here
            // is safe (unlike dropping compressed reference frames).
            val info = MediaCodec.BufferInfo()
            var pending = codec.dequeueOutputBuffer(info, 8_000)
            while (pending >= 0) {
                val next = codec.dequeueOutputBuffer(info, 0)
                if (next >= 0) {
                    codec.releaseOutputBuffer(pending, false) // stale, discard
                    pending = next
                } else {
                    codec.releaseOutputBuffer(pending, true)  // newest, show it
                    break
                }
            }
        } catch (e: Exception) {
            Log.e(tag, "Error decoding frame: ${e.message}")
        }

        statDecodeNs += System.nanoTime() - tStart
        if (++statCount >= 120) {
            Log.i(tag, "decode avg ${statDecodeNs / statCount / 1000}us " +
                       "(input-wait ${statInWaitNs / statCount / 1000}us) over $statCount frames")
            statCount = 0; statDecodeNs = 0; statInWaitNs = 0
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
