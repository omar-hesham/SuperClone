package com.superclone.client

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.util.Log
import android.view.Surface
import com.superclone.client.protocol.Protocol
import java.nio.ByteBuffer

class VideoDecoder(private val surface: Surface, private val width: Int, private val height: Int) {
    private val tag = "SuperClone_Decoder"
    private var decoder: MediaCodec? = null
    private var isConfigured = false
    private var seenKeyframe = false
    @Volatile private var stopRequested = false

    fun start() {
        stopRequested = false
        // Vendor codecs (Huawei included) can reject optional keys at configure
        // time, so walk a ladder from full-featured to bare. A failed configure
        // can poison the codec instance - recreate it per attempt.
        for (attempt in 0..2) {
            try {
                val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height)
                if (attempt <= 1) {
                    // Oversized IDRs overflow heuristic input buffers and leak
                    // the dequeued index - a permanent black screen.
                    format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, Protocol.MAX_VIDEO_PAYLOAD)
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
    private var statRendered = 0
    private var statDroppedOutput = 0

    fun decodeFrame(accessUnit: ByteArray, isConfig: Boolean) {
        val codec = decoder ?: return
        if (!isConfigured || stopRequested) return
        val tStart = System.nanoTime()

        if (!seenKeyframe) {
            if (!isConfig) return // drop-until-keyframe
        }

        try {
            // Admission is lossless while the session is alive. A 10ms miss is
            // codec backpressure, not permission to discard an H.264 reference
            // AU. Retry, and split only if a vendor exposes a smaller buffer
            // than the configured MAX_INPUT_SIZE.
            var offset = 0
            val ptsUs = System.nanoTime() / 1000
            while (offset < accessUnit.size && !stopRequested) {
                val tIn0 = System.nanoTime()
                val inIndex = codec.dequeueInputBuffer(10_000)
                statInWaitNs += System.nanoTime() - tIn0
                if (inIndex < 0) continue

                val buffer: ByteBuffer? = codec.getInputBuffer(inIndex)
                buffer?.clear()
                if (buffer == null || buffer.remaining() == 0) {
                    // Always return a dequeued index; retry this AU unchanged.
                    codec.queueInputBuffer(inIndex, 0, 0, 0, 0)
                    continue
                }

                val chunk = minOf(buffer.remaining(), accessUnit.size - offset)
                buffer.put(accessUnit, offset, chunk)
                offset += chunk
                val flags = if (offset < accessUnit.size) MediaCodec.BUFFER_FLAG_PARTIAL_FRAME else 0
                codec.queueInputBuffer(inIndex, 0, chunk, ptsUs, flags)
            }
            if (stopRequested) return
            if (!seenKeyframe) seenKeyframe = true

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
                    statDroppedOutput++
                    pending = next
                } else {
                    codec.releaseOutputBuffer(pending, true)  // newest, show it
                    statRendered++
                    break
                }
            }
        } catch (e: Exception) {
            Log.e(tag, "Error decoding frame: ${e.message}")
        }

        statDecodeNs += System.nanoTime() - tStart
        if (++statCount >= 120) {
            Log.i(tag, "decode avg ${statDecodeNs / statCount / 1000}us " +
                       "(input-wait ${statInWaitNs / statCount / 1000}us) " +
                       "rendered=$statRendered dropped-output=$statDroppedOutput over $statCount frames")
            statCount = 0; statDecodeNs = 0; statInWaitNs = 0
            statRendered = 0; statDroppedOutput = 0
        }
    }

    /** Lets teardown break a codec-backpressure retry before taking decoderLock. */
    fun requestStop() {
        stopRequested = true
    }

    fun stop() {
        stopRequested = true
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
