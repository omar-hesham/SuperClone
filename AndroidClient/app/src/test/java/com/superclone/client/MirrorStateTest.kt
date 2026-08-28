package com.superclone.client

import com.superclone.client.protocol.Protocol
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class MirrorStateTest {

    private val forward = Protocol.MIRROR_MODE_FORWARD
    private val screen = Protocol.MIRROR_MODE_REVERSE_SCREEN
    private val front = Protocol.MIRROR_MODE_REVERSE_FRONT_CAMERA
    private val back = Protocol.MIRROR_MODE_REVERSE_BACK_CAMERA
    private val smooth = Protocol.MIRROR_PROFILE_SMOOTH
    private val max = Protocol.MIRROR_PROFILE_MAX

    @Test
    fun `screen capture needs the app in the background`() {
        assertEquals(Placement.BACKGROUND, requirementsFor(screen).placement)
    }

    @Test
    fun `a camera needs the app in the foreground`() {
        // Opposite to the screen, which is the whole reason a switch between
        // them has to move the app rather than leave it where it was.
        assertEquals(Placement.FOREGROUND, requirementsFor(front).placement)
        assertEquals(Placement.FOREGROUND, requirementsFor(back).placement)
    }

    @Test
    fun `control is available on the screen and nowhere else`() {
        assertTrue(requirementsFor(screen).controlAvailable)
        assertFalse(requirementsFor(front).controlAvailable)
        assertFalse(requirementsFor(back).controlAvailable)
    }

    @Test
    fun `forward video runs only in forward mode`() {
        assertTrue(requirementsFor(forward).forwardVideoRuns)
        assertFalse(requirementsFor(screen).forwardVideoRuns)
        assertFalse(requirementsFor(back).forwardVideoRuns)
    }

    @Test
    fun `every mode pair has a plan`() {
        val modes = listOf(forward, screen, front, back)
        for (from in modes) {
            for (to in modes) {
                val plan = planTransition(from, smooth, to, smooth)
                if (from == to) {
                    assertTrue("$from to $to should be empty", plan.tearDown.isEmpty() && plan.bringUp.isEmpty())
                } else {
                    assertTrue("$from to $to should do something", plan.tearDown.isNotEmpty() || plan.bringUp.isNotEmpty())
                }
            }
        }
    }

    @Test
    fun `a profile change is a real transition even when the mode is unchanged`() {
        // This is the original defect: quality honoured on start and ignored on
        // change, because a mode comparison saw nothing to do.
        val plan = planTransition(back, smooth, back, max)
        assertTrue(plan.tearDown.contains(Step.ENCODER))
        assertTrue(plan.bringUp.contains(Step.ENCODER))
    }

    @Test
    fun `switching to a camera moves the app forward and drops control`() {
        val plan = planTransition(screen, smooth, front, smooth)
        assertTrue(plan.bringUp.contains(Step.FOREGROUND))
        assertTrue(plan.tearDown.contains(Step.CONTROL))
        assertTrue(plan.bringUp.contains(Step.CAMERA_PERMISSION))
    }

    @Test
    fun `returning to the screen needs consent again`() {
        // A new capture session, and a projection token cannot be reused for a
        // second createVirtualDisplay on recent Android.
        val plan = planTransition(front, smooth, screen, smooth)
        assertTrue(plan.bringUp.contains(Step.CONSENT))
        assertTrue(plan.bringUp.contains(Step.BACKGROUND))
        assertTrue(plan.bringUp.contains(Step.CONTROL))
    }

    @Test
    fun `camera to camera closes the old one first`() {
        // Most devices will not hold two cameras open, so acquire-before-
        // teardown is impossible here and rollback is best effort.
        val plan = planTransition(front, smooth, back, smooth)
        assertTrue(plan.closeCameraFirst)
    }

    @Test
    fun `any reverse mode returning to forward restores video and foreground`() {
        for (from in listOf(screen, front, back)) {
            val plan = planTransition(from, smooth, forward, smooth)
            assertTrue(plan.bringUp.contains(Step.FORWARD_VIDEO))
            assertTrue(plan.bringUp.contains(Step.FOREGROUND))
        }
    }
}
