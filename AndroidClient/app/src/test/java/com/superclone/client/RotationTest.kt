package com.superclone.client

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * The fixture below is a measurement, not a derivation.
 *
 * A test written from the same formula the code uses proves only that the two
 * agree. On 2026-08-28, with the back camera (SENSOR_ORIENTATION 90) and the
 * tablet at ROTATION_90 held normally, the picture arrived 180 degrees over
 * while the preview formula asked for 0. That observation is what these tests
 * are anchored to; everything else follows from it.
 */
class RotationTest {

    @Test
    fun `the measured case comes out as one half turn`() {
        assertEquals(2, cameraQuarterTurns(sensorOrientation = 90, deviceRotationDegrees = 90, isFront = false))
    }

    @Test
    fun `the screen needs no turn`() {
        assertEquals(0, cameraQuarterTurns(sensorOrientation = 0, deviceRotationDegrees = 0, isFront = false))
    }

    @Test
    fun `turning the tablet the other way up undoes the half turn`() {
        assertEquals(0, cameraQuarterTurns(sensorOrientation = 90, deviceRotationDegrees = 270, isFront = false))
    }

    @Test
    fun `the front camera takes the opposite sign`() {
        assertEquals(0, cameraQuarterTurns(sensorOrientation = 270, deviceRotationDegrees = 90, isFront = true))
    }

    @Test
    fun `the result is always a whole number of quarter turns`() {
        for (sensor in listOf(0, 90, 180, 270)) {
            for (device in listOf(0, 90, 180, 270)) {
                for (front in listOf(true, false)) {
                    val turns = cameraQuarterTurns(sensor, device, front)
                    assertEquals("sensor=$sensor device=$device front=$front", true, turns in 0..3)
                }
            }
        }
    }
}
