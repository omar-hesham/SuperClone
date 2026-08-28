package com.superclone.client

import com.superclone.client.protocol.Protocol

/**
 * The reverse pipeline's state model, as pure functions.
 *
 * Deliberately free of Android imports: this is the part that decides what a
 * mode needs and what a change between two modes has to do, and it is the part
 * every defect so far came from. Keeping it runnable on a bare JVM means those
 * decisions can be tested without a tablet, a cable, or a person watching a
 * screen.
 */

enum class Placement { FOREGROUND, BACKGROUND }

enum class Step {
    FORWARD_VIDEO,
    CONSENT,
    FOREGROUND,
    BACKGROUND,
    CAPTURE,
    CONTROL,
    CAMERA,
    CAMERA_PERMISSION,
    ENCODER,
}

data class ModeRequirements(
    val placement: Placement,
    val forwardVideoRuns: Boolean,
    val controlAvailable: Boolean,
    val needsCameraPermission: Boolean,
    val needsProjectionConsent: Boolean,
)

private fun isCamera(mode: Int) =
    mode == Protocol.MIRROR_MODE_REVERSE_FRONT_CAMERA ||
        mode == Protocol.MIRROR_MODE_REVERSE_BACK_CAMERA

/**
 * What a mode requires to run.
 *
 * The two placements are opposite on purpose and it is not an oversight:
 * capturing the screen with the app in front would capture the app, and a
 * camera is refused to an app that is not in front. Placement therefore
 * belongs to the mode, and every transition has to adjust it.
 */
fun requirementsFor(mode: Int): ModeRequirements = when (mode) {
    Protocol.MIRROR_MODE_REVERSE_SCREEN -> ModeRequirements(
        placement = Placement.BACKGROUND,
        forwardVideoRuns = false,
        controlAvailable = true,
        needsCameraPermission = false,
        needsProjectionConsent = true,
    )
    Protocol.MIRROR_MODE_REVERSE_FRONT_CAMERA,
    Protocol.MIRROR_MODE_REVERSE_BACK_CAMERA -> ModeRequirements(
        placement = Placement.FOREGROUND,
        forwardVideoRuns = false,
        // A camera image is not the tablet's screen, so a pointer aimed at it
        // cannot mean anything. Derived, never offered as a choice.
        controlAvailable = false,
        needsCameraPermission = true,
        needsProjectionConsent = false,
    )
    else -> ModeRequirements(
        placement = Placement.FOREGROUND,
        forwardVideoRuns = true,
        controlAvailable = false,
        needsCameraPermission = false,
        needsProjectionConsent = false,
    )
}

data class TransitionPlan(
    val tearDown: Set<Step>,
    val bringUp: Set<Step>,
    /**
     * True when the old camera must be closed before the new one is opened.
     * Most devices will not hold two open at once, so the usual
     * acquire-before-teardown order is impossible and rollback is best effort.
     */
    val closeCameraFirst: Boolean,
)

/**
 * What a change from one `(mode, profile)` to another has to do.
 *
 * Note that the profile is half the key. A change of profile alone keeps the
 * mode, and an earlier version compared only modes - so it saw nothing to do
 * and the quality selector silently stopped working on a running mirror. That
 * was the original defect, and this signature is what prevents it returning.
 */
fun planTransition(fromMode: Int, fromProfile: Int, toMode: Int, toProfile: Int): TransitionPlan {
    if (fromMode == toMode) {
        if (fromProfile == toProfile) {
            return TransitionPlan(emptySet(), emptySet(), closeCameraFirst = false)
        }
        // Same source, different quality: only the encoder is rebuilt.
        return TransitionPlan(setOf(Step.ENCODER), setOf(Step.ENCODER), closeCameraFirst = false)
    }

    val from = requirementsFor(fromMode)
    val to = requirementsFor(toMode)
    val tearDown = mutableSetOf<Step>()
    val bringUp = mutableSetOf<Step>()

    if (from.forwardVideoRuns) tearDown.add(Step.FORWARD_VIDEO)
    if (to.forwardVideoRuns) bringUp.add(Step.FORWARD_VIDEO)
    if (from.controlAvailable) tearDown.add(Step.CONTROL)
    if (to.controlAvailable) bringUp.add(Step.CONTROL)

    if (fromMode == Protocol.MIRROR_MODE_REVERSE_SCREEN) tearDown.add(Step.CAPTURE)
    if (toMode == Protocol.MIRROR_MODE_REVERSE_SCREEN) {
        // Consent every time: this is a fresh capture session, and a projection
        // token cannot be reused for a second createVirtualDisplay.
        bringUp.add(Step.CONSENT)
        bringUp.add(Step.CAPTURE)
    }

    if (isCamera(fromMode)) tearDown.add(Step.CAMERA)
    if (isCamera(toMode)) {
        bringUp.add(Step.CAMERA_PERMISSION)
        bringUp.add(Step.CAMERA)
    }

    if (from.placement != to.placement) {
        bringUp.add(if (to.placement == Placement.FOREGROUND) Step.FOREGROUND else Step.BACKGROUND)
        tearDown.add(if (from.placement == Placement.FOREGROUND) Step.FOREGROUND else Step.BACKGROUND)
    } else if (to.placement == Placement.FOREGROUND && toMode == Protocol.MIRROR_MODE_FORWARD) {
        // Forward wants the app in front even when the previous mode did too,
        // because the previous mode may have been a camera that never moved it.
        bringUp.add(Step.FOREGROUND)
    }

    tearDown.add(Step.ENCODER)
    if (toMode != Protocol.MIRROR_MODE_FORWARD) bringUp.add(Step.ENCODER)

    return TransitionPlan(tearDown, bringUp, closeCameraFirst = isCamera(fromMode) && isCamera(toMode))
}

/**
 * Quarter turns the PC must apply to a camera's frames.
 *
 * The familiar Camera2 formulas answer a different question - how to show a
 * preview on the device's own screen - and using them here produced a picture
 * exactly 180 degrees out. This is anchored to that measurement instead: back
 * camera, sensor 90, device at ROTATION_90, correct answer 180 - which is what
 * `sensorOrientation + deviceRotationDegrees` gives.
 *
 * `deviceRotationDegrees` follows the `Display.getRotation()` convention,
 * measured anticlockwise from the device's natural orientation. An
 * OrientationEventListener reports clockwise degrees and must be converted
 * before it reaches here - changing the source without changing the sense is
 * what made an earlier fix change nothing at all.
 *
 * The front sensor is mirrored, so the reasoning is that it does not just
 * swap which term is subtracted - the whole correction should run the other
 * way. Negating the sum (rather than negating one term of it) is what keeps a
 * diagonal case, sensor and device 180 degrees apart, from landing on the
 * same answer for both cameras: only the sum's sign flip tells them apart.
 *
 * Unlike the back-camera branch above, this is arithmetic consistency, not a
 * device measurement - nobody has held this tablet's front camera up and
 * looked. If it turns out wrong by eye, this branch is what changes; the
 * measured back-camera branch does not.
 */
fun cameraQuarterTurns(sensorOrientation: Int, deviceRotationDegrees: Int, isFront: Boolean): Int {
    val sum = (sensorOrientation + deviceRotationDegrees) % 360
    val degrees = if (isFront) (360 - sum) % 360 else sum
    return (degrees / 90) % 4
}
