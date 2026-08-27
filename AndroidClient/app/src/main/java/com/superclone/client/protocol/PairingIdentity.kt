package com.superclone.client.protocol

import android.content.SharedPreferences
import java.security.SecureRandom

/** Stable tablet identity plus the trust token learned over the physical cable. */
class PairingIdentity(private val prefs: SharedPreferences) {
    private val random = SecureRandom()

    val deviceId: ByteArray by lazy {
        synchronized(this) {
            decode(prefs.getString(KEY_DEVICE_ID, null)) ?: randomBytes().also {
                check(prefs.edit().putString(KEY_DEVICE_ID, encode(it)).commit()) {
                    "could not persist DeviceId"
                }
            }
        }
    }

    @Synchronized
    fun pairingToken(): ByteArray =
        decode(prefs.getString(KEY_PAIRING_TOKEN, null)) ?: ByteArray(Protocol.PAIRING_TOKEN_SIZE)

    @Synchronized
    fun storePairingToken(token: ByteArray) {
        require(token.size == Protocol.PAIRING_TOKEN_SIZE && token.any { it.toInt() != 0 })
        check(prefs.edit().putString(KEY_PAIRING_TOKEN, encode(token)).commit()) {
            "could not persist pairing token"
        }
    }

    fun newSessionEpoch(): Long {
        var epoch: Long
        do epoch = random.nextLong() while (epoch == 0L)
        return epoch
    }

    private fun randomBytes(): ByteArray = ByteArray(Protocol.DEVICE_ID_SIZE).also {
        do random.nextBytes(it) while (it.all { byte -> byte.toInt() == 0 })
    }

    private fun encode(bytes: ByteArray): String =
        bytes.joinToString("") { "%02x".format(it.toInt() and 0xFF) }

    private fun decode(value: String?): ByteArray? {
        if (value == null || value.length != Protocol.DEVICE_ID_SIZE * 2) return null
        return try {
            ByteArray(Protocol.DEVICE_ID_SIZE) { index ->
                value.substring(index * 2, index * 2 + 2).toInt(16).toByte()
            }.takeIf { it.any { byte -> byte.toInt() != 0 } }
        } catch (_: NumberFormatException) {
            null
        }
    }

    private companion object {
        const val KEY_DEVICE_ID = "device_id_v2"
        const val KEY_PAIRING_TOKEN = "pairing_token_v2"
    }
}
