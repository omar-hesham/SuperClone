package com.superclone.client

import android.content.Context
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * A persistent on-device log for the mirror state machine.
 *
 * logcat on this tablet rolls over in seconds under codec spam, which made
 * every "the tablet did something and nobody knows what" investigation a
 * guessing game - the PC got the same treatment earlier (SuperClone.log
 * beside the exe) and the first wedge was found four minutes later. This is
 * the tablet's half: transition decisions land in files/scln.log, readable
 * on a debug build with
 *   adb exec-out run-as com.superclone.client cat files/scln.log
 *
 * Deliberately tiny: synchronized append, trimmed to half when it passes
 * 512KB, never throws into the caller.
 */
object FileLog {
    private const val MAX_BYTES = 512L * 1024
    private val stamp = SimpleDateFormat("MM-dd HH:mm:ss.SSS", Locale.US)

    @Volatile private var file: File? = null

    fun init(context: Context) {
        if (file == null) file = File(context.filesDir, "scln.log")
    }

    @Synchronized
    fun log(line: String) {
        val f = file ?: return
        try {
            if (f.length() > MAX_BYTES) {
                val tail = f.readBytes().let { it.copyOfRange(it.size / 2, it.size) }
                f.writeBytes(tail)
            }
            f.appendText("${stamp.format(Date())} $line\n")
        } catch (_: Exception) {
            // The log must never take the feature down with it.
        }
    }
}
