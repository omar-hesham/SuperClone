package com.superclone.client

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * The back-camera fixture below is a measurement, not a derivation.
 *
 * A test written from the same formula the code uses proves only that the two
 * agree. On 2026-08-28, with the back camera (SENSOR_ORIENTATION 90) and the
 * tablet at ROTATION_90 held normally, the picture arrived 180 degrees over
 * while the preview formula asked for 0. That observation is what
 * `the measured case comes out as one half turn` and
 * `turning the tablet the other way up undoes the half turn` are anchored to.
 *
 * The front-camera case is not that: nobody has held this tablet's front
 * camera up and looked. It is a prediction - the front sensor is mirrored, so
 * whatever correction the back camera needs, the front camera needs the
 * opposite of - carried through the arithmetic and pinned here so a future
 * change can't silently drift from it. If the front camera turns out wrong by
 * eye, `the front-camera case negates the whole correction, not one term of
 * it` is the test whose expected value changes; the back-camera anchor above
 * does not move.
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
    fun `the front-camera case negates the whole correction, not one term of it`() {
        // Unverified by eye - see the class doc. This 0 is a prediction from the
        // mirrored-sensor reasoning, pinned so a change to the arithmetic has to
        // touch this test deliberately instead of drifting past it unnoticed.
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
