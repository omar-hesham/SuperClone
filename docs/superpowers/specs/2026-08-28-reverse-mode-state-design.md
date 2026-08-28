# Reverse-mode state model — design

Status: approved 2026-08-28. Supersedes the ad-hoc source/profile handling
added between `f22b3d5` and `0e8534d`.

## Why this exists

The reverse direction grew one option at a time. Direction, capture source and
quality profile each got their own field, their own message and their own
apply path, and nothing owned the combination. Every defect found on the device
came from that:

- Selecting a camera on a running mirror did nothing. The tablet reported
  `source=screen` and the dashboard went on showing `camera`.
- Switching between the front and back camera stopped working entirely, while
  switching profiles kept working — two paths through the same operation, only
  one of them correct.
- The quality selector was honoured on a fresh start and ignored on a change.
- The dashboard showed a resolution the tablet had never encoded.

None of these are video bugs. They are the same bug: there is no single
authoritative answer to "what is the reverse pipeline doing right now", so
every part of the system keeps its own partial answer and they disagree.

The second audit named this as the release blocker before any of it was
observed. This document is the fix.

## 1. The state

One value replaces direction-plus-source. A contradictory combination cannot be
represented, so it cannot occur:

```
Mode := Forward | ReverseScreen | ReverseFrontCamera | ReverseBackCamera
```

`Forward` is the ordinary drawing mode, PC to tablet. The three `Reverse*`
values each name a complete answer to "what is the tablet sending".

Alongside it, two independent values:

```
Profile  := Smooth | Sharp | Max      // quality target for any Reverse* mode
Revision := uint32                    // increments on every desired change
```

The dashboard keeps its two rows — a direction row and a source row — because
that is how the choice reads to a user. Both rows write into the single `Mode`.
Choosing a camera sets `Mode` to that camera and moves the direction row to
Tablet→PC by itself; choosing PC→Tablet sets `Mode` to `Forward`.

### Desired vs applied

The PC owns **desired** state. The tablet reports **applied** state. They are
separate values and the dashboard never conflates them:

| | Owner | Meaning |
|---|---|---|
| desired | PC | what the user asked for, with a revision |
| applied | tablet | what is actually running, right now |
| pending | PC | a desired revision the tablet has not answered yet |

The dashboard renders **applied**, marks **pending** visibly, and never shows a
value that nothing is doing.

## 2. What each mode requires

This table is the specification. Transition code reads it rather than deciding
case by case.

| Mode | App placement | Forward video | PC control | Camera permission |
|---|---|---|---|---|
| `Forward` | foreground | running | pen from tablet | not needed |
| `ReverseScreen` | **background** | paused | **available** | not needed |
| `ReverseFrontCamera` | **foreground** | paused | **unavailable** | **required** |
| `ReverseBackCamera` | **foreground** | paused | **unavailable** | **required** |

Two rows of that table are the reason the camera never worked on a switch:

- **Screen capture needs the app in the background.** Otherwise MediaProjection
  captures the SuperClone activity — the PC's own video fed back to it.
- **Camera capture needs the app in the foreground.** Android denies the camera
  to a background app, and the app is backgrounded precisely because the
  previous mode wanted it there.

These requirements are opposite. Placement therefore belongs to the mode, not
to the mirror as a whole, and every transition adjusts it.

`PC control` is derived, never chosen: a camera image is not the tablet's
screen, so pointing at it cannot mean anything. Control returns by itself when
the mode returns to `ReverseScreen`.

## 3. Wire format

One message each way, each carrying the whole state. Nothing is a delta, so
messages cannot arrive out of order in a way that matters, and re-sending an
unchanged state is a no-op.

### PC → tablet — `MSG_MIRROR_REQUEST` (0x14)

| Bytes | Field | Notes |
|---|---|---|
| 0–3 | `revision` | uint32, big-endian |
| 4 | `mode` | 0 Forward, 1 ReverseScreen, 2 ReverseFront, 3 ReverseBack |
| 5 | `profile` | 0 Smooth, 1 Sharp, 2 Max |
| 6–7 | reserved | zero |

### Tablet → PC — `MSG_MIRROR_STATUS` (0x15)

| Bytes | Field | Notes |
|---|---|---|
| 0–3 | `revision` | the desired revision this reports on |
| 4 | `mode` | what is **actually** running |
| 5 | `profile` | what is **actually** running |
| 6–7 | `width` | uint16, encoded width |
| 8–9 | `height` | uint16, encoded height |
| 10 | `fps` | encoded frame rate |
| 11 | `quarterTurns` | rotation the PC must apply, 0–3 |
| 12 | `result` | 0 applied, 1 failed and rolled back, 2 failed and stopped |
| 13 | `reason` | see below; meaningful when `result` is non-zero |
| 14–15 | reserved | zero |

Both keep their existing message types. A status shorter than 16 bytes is read
as the older format so a mismatched pair still connects and reports something
true, rather than failing silently.

### Failure reasons

```
0 None
1 CameraPermissionDenied
2 CameraUnavailable        // no such camera, or another app holds it
3 ProfileUnsupported       // encoder rejects every size for this profile
4 EncoderFailed            // codec configure/start failed
5 ConsentDenied            // MediaProjection consent refused
6 ActivityUnavailable      // could not bring the app forward
```

Each maps to one sentence in the dashboard. The reason a mode did not apply
should be readable on screen, not recoverable from a log.

## 4. Applying a change

The tablet applies a whole desired state as one operation:

1. Compare desired mode with applied mode; consult the table in §2 for the
   placement, permission and capture each requires.
2. Move the app if the placement differs, and wait for it to actually be there.
3. Acquire what the new mode needs — camera permission, a camera — **before**
   tearing down what the old mode holds.
4. Tear down the old capture, build the new one.
5. On any failure, restore the previous mode completely and report
   `result = failed and rolled back` with a reason.
6. If the previous mode cannot be restored either, stop and report
   `result = failed and stopped`.

Step 3 is the ordering that matters: proving the new mode can be built before
destroying the working one is what makes a failed switch harmless.

### Transitions

| From → to | Torn down | Brought up |
|---|---|---|
| `Forward` → `ReverseScreen` | forward video | consent, background, capture, control |
| `ReverseScreen` → camera | capture, **control** | **foreground**, camera permission, camera |
| camera → other camera | the camera | the other camera |
| camera → `ReverseScreen` | camera, **foreground** | **background**, capture, **control** |
| any `Reverse*` → `Forward` | everything reverse | forward video |

Camera-to-camera is the case that was broken. Nothing in that row can fail for
a reason the previous row did not already resolve: consent, permission and
placement are all already correct, and only the camera device changes.

## 5. Rotation

Camera sensors are mounted at a fixed angle to the device — 90° on this
tablet's back camera, 270° on its front — and frames reach the encoder at that
angle. The camera writes directly into the encoder's input surface, so there is
nothing on the tablet between them to turn the picture.

The tablet computes the angle and sends it; the PC turns the picture in the
video processor it already runs for every frame. Doing it there corrects the
window and the virtual camera together.

```
back:  (sensorOrientation - deviceOrientation + 360) % 360
front: (sensorOrientation + deviceOrientation) % 360
```

`deviceOrientation` must be the **physical** orientation of the device. The
first attempt read it from `WindowManager`, which reflects the activity's
locked landscape rather than how the tablet is being held — which is why that
fix changed nothing. It comes from an orientation listener instead, and is
re-evaluated whenever the device turns: a new status goes out with the new
`quarterTurns`, same revision, `result = applied`. No request, no click.

Rotation is zero for `ReverseScreen`, which needs no correction.

## 6. Failure and staleness

- **Stale replies are dropped.** A status whose revision is older than the one
  the PC is waiting on cannot change displayed state. Clicking three times
  quickly cannot leave the dashboard on an old answer.
- **Unsolicited status is truth.** The tablet reports on its own when something
  changes underneath it — consent revoked, camera taken by another app, the
  user stopping the mirror on the tablet. It carries the current revision and
  `result = applied`, because it describes what is now running.
- **Timeout.** No status for a desired revision within 8 seconds: the dashboard
  returns to the last applied state and says the tablet did not answer.
- **Session loss forces `Forward`.** The tablet cannot report that it stopped
  over a link that is gone, so losing the reverse session sets applied mode to
  `Forward` locally and resumes forward video.

## 7. Dashboard rules

1. Render applied state. A pending request is shown as pending, not as fact.
2. A failed request corrects itself on screen, with the reason in words.
3. The direction and source rows both write `Mode`; selecting a camera moves
   the direction row by itself.
4. The quality row shows the applied profile, so a fallback is visible.
5. The Live line shows the encoded geometry and rate the tablet reported.
6. Control availability is displayed, not offered as a choice.

## 8. Testing

The three defects found on the device were all reachable without a device. That
is the point of this section.

**Without hardware:**

| Test | Catches |
|---|---|
| Transition table as a pure function | a switch that tears down or builds the wrong thing; any mode pair with undefined behaviour |
| `chooseEncoder(profile)` against recorded capabilities | a profile returning a size the encoder does not support |
| Rotation arithmetic over every (sensor × device) pair | the upside-down camera |
| Protocol round-trip and truncated/oversized payloads | a field written one way and read another |
| Revision ordering | a stale reply changing state |

**With hardware,** through the on-demand harness: consent, real camera
behaviour, thermals, and the physical rotation that only a person can perform.

## 9. Code changes

| Area | Change |
|---|---|
| `Protocol.h` / `Protocol.kt` | replace the mirror request/status payloads with the layouts in §3 |
| `StatusBoard.h` | one desired mode + revision; applied block; drop the separate source/direction fields |
| `AppUi.cpp` | both rows write `Mode`; render applied; show reasons |
| `Main.cpp` | send whole desired state on change; accept status by revision |
| `ReverseCapture.kt` | apply a whole mode: placement, permission, source, encoder, with rollback |
| `MainActivity.kt` | own the placement moves and the permission prompt for a mode |
| `ReverseSource.kt` | rotation from the physical device orientation |
| `ReverseRenderer.cpp` | already rotates; keep |

## 10. Out of scope

Portrait control mapping, Arabic text injection, the resource benchmark, and
Wi-Fi control remain where they are. They are listed in the decision document
and none of them is blocked by this work.
