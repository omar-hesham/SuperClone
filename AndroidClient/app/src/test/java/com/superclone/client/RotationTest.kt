package com.superclone.client

import org.junit.Assert.assertEquals
import org.junit.Test

/**
 * Both camera fixtures below are measurements, not derivations.
 *
 * A test written from the same formula the code uses proves only that the two
 * agree, so the anchors are what somebody actually saw on the device:
 *
 * 2026-08-29, device at ROTATION_90, back camera (SENSOR_ORIENTATION 90):
 * correct answer 0. The previous fixture here pinned 2 to a 2026-08-28
 * "measurement" of the opposite - and the shipped picture was 180 degrees
 * over. The tiebreaker between the two contradicting observations was the
 * virtual-camera path, which applies no rotation at all: its picture was
 * upright while the rotated window was inverted, so the decoded frame needed
 * no turn. Whatever the 08-28 session measured, it was not this pipeline.
 *
 * Same day, front camera (SENSOR_ORIENTATION 270), same rotation: confirmed
 * correct by eye at 0 - that one graduated from prediction to measurement
 * without changing value.
 */
class RotationTest {

    @Test
    fun `the measured back-camera case needs no turn`() {
        assertEquals(0, cameraQuarterTurns(sensorOrientation = 90, deviceRotationDegrees = 90, isFront = false))
    }

    @Test
    fun `the screen needs no turn`() {
        assertEquals(0, cameraQuarterTurns(sensorOrientation = 0, deviceRotationDegrees = 0, isFront = false))
    }

    @Test
    fun `turning the tablet the other way up is a half turn from the measured pose`() {
        // ROTATION_270 is 180 degrees of device from the measured ROTATION_90,
        // so the correction must differ from the anchor by exactly two quarter
        // turns. Standard-formula prediction, not yet eyeballed.
        assertEquals(2, cameraQuarterTurns(sensorOrientation = 90, deviceRotationDegrees = 270, isFront = false))
    }

    @Test
    fun `the measured front-camera case needs no turn`() {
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
