package com.superclone.client

import android.media.MediaCodec
import android.media.MediaFormat
import android.util.Log
import android.view.Surface
import java.nio.ByteBuffer

class VideoDecoder(private val surface: Surface, private val width: Int, private val height: Int) {
    private val TAG = "SuperClone_Decoder"
    private var decoder: MediaCodec? = null
    private var isConfigured = false

    fun start() {
        try {
            val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height)
            decoder = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
            decoder?.configure(format, surface, null, 0)
            decoder?.start()
            isConfigured = true
            Log.d(TAG, "Decoder started for $width x $height")
        } catch (e: Exception) {
            Log.e(TAG, "Failed to start decoder: ${e.message}")
            isConfigured = false
        }
    }

    fun decodeFrame(nalUnit: ByteArray) {
        if (!isConfigured || decoder == null) return

        try {
            val inIndex = decoder!!.dequeueInputBuffer(10000)
            if (inIndex >= 0) {
                val buffer: ByteBuffer? = decoder!!.getInputBuffer(inIndex)
                buffer?.clear()
                buffer?.put(nalUnit)
                decoder!!.queueInputBuffer(inIndex, 0, nalUnit.size, System.currentTimeMillis(), 0)
            }

            val info = MediaCodec.BufferInfo()
            var outIndex = decoder!!.dequeueOutputBuffer(info, 10000)
            while (outIndex >= 0) {
                decoder!!.releaseOutputBuffer(outIndex, true)
                outIndex = decoder!!.dequeueOutputBuffer(info, 0)
            }
        } catch (e: Exception) {
            Log.e(TAG, "Error decoding frame: ${e.message}")
        }
    }

    fun stop() {
        isConfigured = false
        try {
            decoder?.stop()
            decoder?.release()
        } catch (e: Exception) {
            Log.e(TAG, "Error releasing decoder: ${e.message}")
        }
        decoder = null
    }
}
