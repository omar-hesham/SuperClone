package com.superclone.client

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.util.Log
import android.view.Surface
import com.superclone.client.protocol.Protocol
import java.nio.ByteBuffer

class VideoDecoder(
    private val surface: Surface,
    private val width: Int,
    private val height: Int,
    private val codec: Int = Protocol.CODEC_AVC,
    private val onVideoSizeChanged: (width: Int, height: Int) -> Unit = { _, _ -> },
) {
    // The server chooses the codec and says so in HELLO_ACK. This machine has an
    // unused Intel HEVC encoder, and the only way to know whether it is actually
    // faster here is to run it end to end.
    private val mime = if (codec == Protocol.CODEC_HEVC) MediaFormat.MIMETYPE_VIDEO_HEVC
                       else MediaFormat.MIMETYPE_VIDEO_AVC
    private val tag = "SuperClone_Decoder"
    private var decoder: MediaCodec? = null
    private var isConfigured = false
    private var seenKeyframe = false
    @Volatile private var stopRequested = false
    private var outputThread: Thread? = null

    fun start() {
        stopRequested = false
        // Vendor codecs (Huawei included) can reject optional keys at configure
        // time, so walk a ladder from full-featured to bare. A failed configure
        // can poison the codec instance - recreate it per attempt.
        for (attempt in 0..2) {
            try {
                val format = MediaFormat.createVideoFormat(mime, width, height)
                if (attempt <= 1) {
                    // Oversized IDRs overflow heuristic input buffers and leak
                    // the dequeued index - a permanent black screen.
                    format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, Protocol.MAX_VIDEO_PAYLOAD)
                    // Realtime priority + high operating rate discourage the
                    // codec from buffering frames it could render now.
                    format.setInteger(MediaFormat.KEY_PRIORITY, 0)
                    format.setInteger(MediaFormat.KEY_OPERATING_RATE, 120)
                    // The stream can switch live between the 1920x1080 physical
                    // screens and the 2456x1600 drawing display.
                    format.setInteger(MediaFormat.KEY_MAX_WIDTH, maxOf(width, 2456))
                    format.setInteger(MediaFormat.KEY_MAX_HEIGHT, maxOf(height, 1600))
                }
                if (attempt == 0 && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                }
                val codec = MediaCodec.createDecoderByType(mime)
                try {
                    codec.configure(format, surface, null, 0)
                    codec.start()
                    outputThread = Thread({ drainLoop(codec) }, "superclone-decoder-out")
                        .apply { isDaemon = true; start() }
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
    private var statDecodeUsTotal = 0L
    private var statDecodeSamples = 0L
    private var statDecodeUsWorst = 0L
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

        } catch (e: Exception) {
            Log.e(tag, "Error decoding frame: ${e.message}")
        }

        statDecodeNs += System.nanoTime() - tStart
        if (++statCount >= 120) {
            Log.i(tag, "submit avg ${statDecodeNs / statCount / 1000}us " +
                       "(input-wait ${statInWaitNs / statCount / 1000}us) over $statCount frames")
            statCount = 0; statDecodeNs = 0; statInWaitNs = 0
        }
    }


    /**
     * Output lives on its own thread, and that is the entire point.
     *
     * Draining only after submitting the next input meant a frame finished
     * decoding in ~1.5ms and then sat in the codec for the rest of the frame
     * interval, because nobody asked for it until the following frame arrived.
     * Measured on the MatePad: 17.7ms average from queueInputBuffer to
     * releaseOutputBuffer, worst 42ms - larger than capture, encode and send on
     * the PC combined. Asking continuously hands each frame to the Surface the
     * moment it is ready.
     */
    private fun drainLoop(codec: MediaCodec) {
        val info = MediaCodec.BufferInfo()
        var rendered = 0
        var ageTotalUs = 0L
        var ageSamples = 0L
        var ageWorstUs = 0L
        var dropped = 0

        while (!stopRequested) {
            val index = try {
                codec.dequeueOutputBuffer(info, 10_000)
            } catch (e: IllegalStateException) {
                return   // codec torn down under us
            }
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                val format = codec.outputFormat
                val outputWidth = if (format.containsKey("crop-left") &&
                    format.containsKey("crop-right")) {
                    format.getInteger("crop-right") - format.getInteger("crop-left") + 1
                } else format.getInteger(MediaFormat.KEY_WIDTH)
                val outputHeight = if (format.containsKey("crop-top") &&
                    format.containsKey("crop-bottom")) {
                    format.getInteger("crop-bottom") - format.getInteger("crop-top") + 1
                } else format.getInteger(MediaFormat.KEY_HEIGHT)
                if (Protocol.isValidVideoSize(outputWidth, outputHeight)) {
                    onVideoSizeChanged(outputWidth, outputHeight)
                }
                continue
            }
            if (index < 0) continue

            // Still drop a backlog if one ever forms: queuing stale images to
            // the Surface costs a frame of visible lag per buffer.
            var pending = index
            while (true) {
                val next = try { codec.dequeueOutputBuffer(info, 0) } catch (e: IllegalStateException) { return }
                if (next < 0) break
                try { codec.releaseOutputBuffer(pending, false) } catch (e: IllegalStateException) { return }
                dropped++
                pending = next
            }

            val ageUs = System.nanoTime() / 1000 - info.presentationTimeUs
            if (ageUs in 0..2_000_000) {
                ageTotalUs += ageUs
                ageSamples++
                if (ageUs > ageWorstUs) ageWorstUs = ageUs
            }
            try { codec.releaseOutputBuffer(pending, true) } catch (e: IllegalStateException) { return }

            if (++rendered >= 120) {
                Log.i(tag, "on-tablet ${if (ageSamples > 0) ageTotalUs / ageSamples else 0}us avg, " +
                           "${ageWorstUs}us worst | rendered=$rendered dropped-output=$dropped")
                rendered = 0; ageTotalUs = 0; ageSamples = 0; ageWorstUs = 0; dropped = 0
            }
        }
    }

    /** Lets teardown break a codec-backpressure retry before taking decoderLock. */
    fun requestStop() {
        stopRequested = true
    }

    fun stop() {
        stopRequested = true
        isConfigured = false
        // Join BEFORE release: the drain thread is inside dequeueOutputBuffer.
        try { outputThread?.join(500) } catch (_: InterruptedException) {}
        outputThread = null
        try {
            decoder?.stop()
            decoder?.release()
        } catch (e: Exception) {
            Log.e(tag, "Error releasing decoder: ${e.message}")
        }
        decoder = null
    }
}
