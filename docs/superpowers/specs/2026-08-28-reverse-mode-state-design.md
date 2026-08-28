# Reverse-mode state model — design

Status: approved with amendments 2026-08-28. Supersedes the ad-hoc
source/profile handling added between `f22b3d5` and `0e8534d`.

Amended twice. The first round closed revision semantics (§6), serialized
transition execution (§4), camera-to-camera acquisition (§4) and protocol
version negotiation (§3).

The second round closed five more, of which two were this document reproducing
the very defects it exists to prevent: a transition keyed on mode alone would
have skipped a profile-only change, which is the original "quality honoured on
start, ignored on change" bug; and the general sequence backgrounded the app
before asking for consent, contradicting the transition table on the same page.
Also corrected: the concurrent-camera exception, which Camera2 does not permit
as written; progress reporting, which could not survive a dialog left open; and
the rotation sign convention, which changed its source without changing its
arithmetic.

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

**Desired state is the pair `(Mode, Profile)`, and both halves take part in
every comparison.** A change to either is a real transition. Keying on `Mode`
alone would make `ReverseFrontCamera + Smooth → ReverseFrontCamera + Max` look
like no change at all — which is the original defect this document exists to
remove, reintroduced one level up.

While `Mode` is `Forward` no reverse encoder is running, so `Profile` is a
stored preference rather than a description of anything. It is carried and
shown as the target the next reverse mode will use, never as a live
configuration.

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
| 12 | `result` | see below |
| 13 | `reason` | see below |
| 14 | `flags` | bit 0: this status was not requested |
| 15 | reserved | zero |

`result` values:

```
0 Applied            // the desired mode is running
1 RolledBack         // it could not be, the previous mode was restored
2 Stopped            // neither could run; mode reports Forward and forward
                     // video resumes, matching the session-loss rule in §6
3 InProgress         // still working; not an outcome. Sent on starting a
                     // transition and every ~2 s until it settles, with the
                     // stage in `reason`.
```

`InProgress` carries its stage so the dashboard can say what is being waited
on: `AwaitingConsent`, `AwaitingPermission`, `MovingActivity`, `OpeningCamera`,
`StartingEncoder`, `AwaitingUserAction`. An earlier draft had a one-shot `AwaitingUser` that reset the
timeout once — which fails a consent dialog left open for a minute, and fails a
camera that takes a long time to open on a hot device with no dialog at all. A
repeating pulse makes the timeout mean what §6 says it means: silence, not
work.

`reason` is meaningful whenever it is non-zero, **including with
`result = Applied`**: a mode that came up on a lower profile than asked is a
success worth reporting as degraded, and the dashboard says so rather than
silently showing a profile the user did not choose.

### Version negotiation

Tolerant parsing is not enough on its own. A new PC sending the new request
layout to an old tablet would have its bytes read against the old layout, which
is worse than a clean refusal. The two agree at handshake instead:

- HELLO and HELLO_ACK each carry a one-byte mirror-protocol version in a
  currently-reserved byte of their existing fixed-size payloads, so neither
  message changes length and an old peer ignores it as it always has.
- **An absent or zero version means version 1**, the old layouts.
- The negotiated version is `min(local, peer)`, evaluated on both sides from
  the same two numbers so they cannot disagree.
- At version 2 or above: the layouts in this section. Otherwise the old
  single-byte request and status, with the dashboard offering only what the old
  protocol can express.

Reading a short status as the old format stays as a second line of defence, not
as the mechanism.

### Failure reasons

```
0 None
1 CameraPermissionDenied
2 CameraUnavailable        // no such camera, or another app holds it
3 ProfileUnsupported       // encoder rejects every size for this profile
4 EncoderFailed            // codec configure/start failed
5 ConsentDenied            // MediaProjection consent refused
6 ActivityUnavailable      // could not bring the app forward
7 TabletTimeout            // the tablet's own apply step ran out of time
8 ThermalThrottled         // the device refused the camera or rate while hot
```

Each maps to one sentence in the dashboard. The reason a mode did not apply
should be readable on screen, not recoverable from a log.

## 4. Applying a change

### One at a time

Every transition runs on a **single serialized executor** on the tablet. This
is not the same protection as dropping stale replies: revisions keep the PC's
*view* honest, but nothing stopped two transitions from *executing* at once.
Clicking Screen → Front → Back quickly could start one transition, let the next
in during a permission or camera callback, and have a third arrive while the
first was rolling back — leaving the device holding resources from three
different modes.

So: one transition at a time, and at every point where it waits — placement,
permission, camera open, encoder start — it re-reads the latest desired
revision. If a newer one has arrived, the current transition is abandoned at
that checkpoint and the executor goes straight to the newest desired state.
Intermediate revisions may be skipped entirely; only the newest matters, and
only its outcome is reported.

### The sequence

Order matters more than it first appears. Anything the user must answer has to
happen **while the activity is in front**, and only then may the app move to
wherever the target mode needs it. An earlier draft moved the app first, which
would have sent it to the background and then raised a MediaProjection consent
dialog there — a dialog nobody could see. The transition table had the right
order and the sequence contradicted it.

1. Snapshot the desired `(Mode, Profile, Revision)`.
2. **Preflight** — every check that opens nothing: does the camera exist, is
   the permission already held, does the encoder support a size for this
   profile, is fresh consent required.
3. **Satisfy what the user must answer, with the activity in front**: camera
   permission, MediaProjection consent. Bring the activity forward for this
   regardless of where the target mode will finally want it.
4. Re-check the revision; a newer desired state abandons this one here.
5. Ensure the foreground service is running with the types the target needs.
6. **Move the activity to the placement the target mode requires** (§2), and
   confirm it arrived.
7. Re-check the revision.
8. **Acquire** the target's resources and tear down what they replace — see
   camera-to-camera for the case where that order inverts.
9. Commit the applied state and report it.

Preflight is separated from acquire because a check that opens nothing can run
while the old mode is still live, which is what makes most failures free.

On failure at any step, restore the last **fully applied** state — not the one
being abandoned — and report `RolledBack` with a reason. If that cannot be
restored either, report `Stopped` with mode `Forward`, move the activity to the
foreground `Forward` requires, and resume forward video.

### Abandoning a transition

A checkpoint that finds a newer revision must first release whatever this
transition already took: a camera opened, an encoder started, a foreground move
it made. It never leaves them for the next transition to discover. Only fully
applied states are rolled back to; a half-built one is torn down, never
adopted.

### Moving the app

Android restricts an app in the background from starting its own activity, and
has tightened this in every recent release. The mechanism is **demonstrated
working on this device**: after a mirror stops, the activity returns to the
foreground by itself and the camera start that follows finds it there.

That is evidence from one device, and nothing more. In particular it must not
be assumed to be permitted merely because a foreground service is running —
a foreground service is Android's way of working *without* interrupting the
user with an activity, not a licence to raise one. So:

- The move is attempted with `FLAG_ACTIVITY_REORDER_TO_FRONT`.
- Completion is confirmed by the activity's own `onResume`, never assumed, with
  a timeout after which the transition fails as `ActivityUnavailable` rather
  than continuing to a camera that will be refused.
- Where it is blocked, the fallback asks rather than forces: the existing
  service notification gains a "Continue" action whose `PendingIntent` brings
  the activity forward. The transition reports `InProgress /
  AwaitingUserAction` and proceeds only once `onResume` confirms. A full-screen
  intent is deliberately not used — it is meant for calls and alarms and is
  restricted accordingly.

The placement column in §2 does not change either way; only how it is
satisfied.

### Transitions

| From → to | Torn down | Brought up |
|---|---|---|
| `Forward` → `ReverseScreen` | forward video | **consent**, background, capture, control |
| `ReverseScreen` → camera | capture, **control** | **foreground**, camera permission, camera |
| camera → other camera | camera, encoder if the size differs | the other camera, encoder if the size differs |
| camera → `ReverseScreen` | camera, **foreground** | **consent**, **background**, capture, **control** |
| any `Reverse*` → `Forward` | everything reverse | forward video, **foreground** |
| same mode, new profile | encoder | encoder at the new profile |

Three rows earn a note. Returning to `ReverseScreen` from a camera needs
**consent again**: it is a new capture session, and recent Android releases do
not let a projection token be reused for a second `createVirtualDisplay`.
`Forward` requires the foreground, so any return to it moves the activity as
well as restarting the video.

The last row is the one that would otherwise have been missed entirely. A
profile change keeps the mode, so a naive "has the mode changed?" test skips it
and the quality selector stops working on a running mirror — the original bug,
exactly. For `ReverseScreen` the encoder is rebuilt against the same
VirtualDisplay; for a camera the camera stays open and only the encoder is
replaced, unless the new profile needs a size the current camera session cannot
feed, in which case the camera is reconfigured too.

### Camera to camera

This row is the one exception to acquire-before-teardown, and pretending
otherwise would be worse than admitting it. Most devices cannot hold two
cameras open at once — `getConcurrentCameraIds()` reports which combinations,
if any, are permitted, and an empty result is normal. The other camera can also
be held by another app, refused while the device is hot, or offer different
supported sizes so the encoder has to be rebuilt.

So the order here is always:

```
preflight the new camera → close the old → open the new
    → on failure, reopen the old (best effort)
```

Rollback is **best effort** on this path, not guaranteed: the old camera may
itself fail to reopen, in which case the result is `Stopped`. That is the
honest cost of a device that will not hold both.

An earlier draft kept the general acquire-before-teardown order for devices
whose `getConcurrentCameraIds()` permits the pair, and promised guaranteed
rollback there. That was wrong twice over. Camera2 requires already-open
cameras with configured sessions to be closed before a concurrent set can be
configured, so the old camera cannot simply stay running as a fallback. And we
are switching between cameras, never using both — a second code path buying no
user-visible benefit is complexity for its own sake, of exactly the kind that
produced the defects this document exists to remove.

One order, one set of guarantees, on every device.

## 5. Rotation and mirroring

Camera sensors are mounted at a fixed angle to the device and frames reach the
encoder at that angle. The camera writes directly into the encoder's input
surface, so there is nothing on the tablet between them to turn the picture.

The tablet computes the angle and sends it; the PC turns the picture in the
video processor it already runs for every frame. Doing it there corrects the
window and the virtual camera together.

```
back:  (sensorOrientation + deviceOrientation) % 360
front: (360 - (sensorOrientation + deviceOrientation) % 360) % 360
```

**`deviceOrientation` in those formulas is the `Display.getRotation()`
convention** — 0/90/180/270 measured anticlockwise from the device's natural
orientation. `OrientationEventListener` reports clockwise degrees, the opposite
sense, so its reading is converted before it is used:

```
deviceOrientation = (360 - quantise(listenerDegrees)) % 360
```

Getting this wrong is the same class of mistake as the first attempt, which
changed where the number came from without changing the arithmetic that
consumed it, and therefore changed nothing. The conversion is stated here
because the formulas above are inherited from the `Display.getRotation()` world
and silently disagree with the new source.

`sensorOrientation` is always read from `SENSOR_ORIENTATION` for the camera in
use. It happens to be 90 on this tablet's back camera and 270 on its front, but
those numbers are never assumed — some devices report differently, and folding
devices can change it at runtime.

`deviceOrientation` is the **physical** orientation of the device. The first
attempt read it from `WindowManager`, which reflects the activity's locked
landscape rather than how the tablet is being held — which is why that fix
changed nothing. It comes from an orientation listener instead:

- `ORIENTATION_UNKNOWN` (device flat) keeps the last known value rather than
  snapping to zero.
- Continuous degrees are quantised to 0/90/180/270 with a band around each
  boundary, so a tablet held near 45° does not oscillate.
- A change must hold for a short debounce before it is sent, so tilting the
  device does not produce a stream of status messages.

Rotation is zero for `ReverseScreen`, which needs no correction. A
`quarterTurns` outside 0–3 is treated as 0 and logged, so a misaligned byte
cannot rotate the picture into nonsense.

### Front camera is not mirrored

The front camera is delivered **unmirrored** — what a real webcam does, and
what the people on the far end of a call expect. Writing behind you stays
readable. A mirrored preview is a nicety for the person adjusting themselves,
and it is the tablet's own screen that would be the place for it, not the
stream.

Rotation alone does not decide this, which is why it is stated: without saying
so, an implementation could reasonably do either.

## 6. Which status the PC believes

Everything here follows from one rule, stated once so the cases stop
contradicting each other:

> A status is **accepted** when it describes the present. It is **dropped**
> only when a newer desired revision has already been answered.

The earlier draft said "drop stale replies" and "unsolicited status is truth"
in the same section, which cannot both hold: another app taking the camera
mid-transition produces an unsolicited status carrying an older revision, and
the first rule would throw away the only report of what actually happened.

### The rules

- **Revisions reset per session.** A generation is assigned on connect and
  revisions restart at zero on both sides, so a PC restart cannot find itself
  behind a tablet that remembers a higher number. The PC sends its full desired
  state as the first message of every session — free, because re-sending an
  unchanged state does nothing. The tablet **discards any queued outbound
  status on disconnect** rather than flushing it into the next connection,
  which is what makes a cross-generation status impossible by construction
  instead of something to detect.
- **Unsolicited status is always accepted.** Byte 14 bit 0 marks it. It carries
  the tablet's current revision and reports what is running now: consent
  revoked, camera lost to another app, the user stopping the mirror on the
  tablet. It is never compared against a pending revision, because it is not a
  reply to one.
- **A terminal status is accepted when its revision is at least the highest
  already answered.** Terminal means `Applied`, `RolledBack` or `Stopped` — all
  three answer a revision, and the PC tracks `highestTerminalRevision` across
  all of them. Saying "newest applied" was wrong: after revision 20 came back
  `RolledBack`, a late terminal reply for 19 would still have been let in.
  The test is not "equal to the pending one" either — a reply that arrives
  after the dashboard gave up waiting still describes the present, and
  discarding it would leave something older on screen.
- **`InProgress` is not terminal and follows a different rule.** It reports on
  work, not on the present, so it is accepted **only** when its revision is the
  one currently pending. TCP orders each direction separately, so an
  `InProgress` for revision 10 can arrive after the user has already moved to
  11; letting it through would restart the wrong timer and describe the wrong
  request. It never advances `highestTerminalRevision` and never changes
  applied state.
- **Revision comparison is wrap-safe** — the difference is taken as a signed
  32-bit value rather than compared directly, so a counter that wraps does not
  invert the ordering.
- **Progress resets the timer.** Each accepted `InProgress` restarts the wait
  and updates what the dashboard says it is waiting for. Because the tablet
  repeats it every couple of seconds until the transition settles, a consent
  dialog left open for a minute and a camera that is slow to open on a hot
  device are handled by the same mechanism, with no special case for either.
- **Timeout is 8 seconds of silence**, not 8 seconds of work — it can only
  expire when the tablet has genuinely gone quiet. On expiry the PC re-sends
  the same revision once, then returns the dashboard to the last applied state.
  The tablet compares the **revision**, not the state, so a re-send of one it
  is already working on is ignored rather than restarting the transition.
- **All applied-state changes and all status writes are serialized through one
  owner on the tablet**, and each status is stamped from the same atomic
  snapshot it reports. Camera-disconnected, projection-stopped and
  consent-revoked callbacks arrive on threads of their own; without this, one
  could compose an unsolicited status while another sends a newer one, and the
  older would reach the socket last. Ordering on the wire has to mean ordering
  of snapshots, or "unsolicited status is always accepted" becomes a way to
  install stale state.
- **Session loss allows a reconnect window.** The dashboard shows the mirror as
  reconnecting for up to 10 seconds rather than dropping to `Forward` at once —
  a Wi-Fi blink should not cost the user their mode. Forward video resumes
  immediately regardless, since nothing is arriving. If the session returns
  within the window the PC re-sends its desired state under the new generation;
  if it does not, applied mode becomes `Forward`.
- **The tablet holds its mode for the same window.** If it tore the projection
  down the instant the socket dropped, reconnecting would need fresh consent
  and the window would buy nothing. It keeps capture alive, discards frames it
  cannot send, and gives up on the same 10-second clock.

## 7. Dashboard rules

1. Render applied state. A pending request is shown as pending, not as fact.
2. A failed request corrects itself on screen, with the reason in words.
3. The direction and source rows both write `Mode`; selecting a camera moves
   the direction row by itself.
4. The quality row shows the applied profile, so a fallback is visible.
5. The Live line shows the encoded geometry and rate the tablet reported.
6. Control availability is displayed, not offered as a choice.
7. While a session is reconnecting the mirror is shown as reconnecting, and
   forward video is already running again — the window does not wait on the
   reconnect to say so.

## 8. Testing

The three defects found on the device were all reachable without a device. That
is the point of this section.

**Without hardware:**

| Test | Catches |
|---|---|
| Transition table as a pure function | a switch that tears down or builds the wrong thing; any mode pair with undefined behaviour |
| Message sequences against the dashboard's accept/drop logic | the contradiction §6 was rewritten to remove — the canonical case is `request 5 → unsolicited 4 → status 5 RolledBack`, which must leave the dashboard on what is running, not on a mode that stopped existing |
| Rapid request sequences | a transition abandoned mid-permission; revisions skipped; the executor ending on anything but the newest desired state |
| Reconnect | revisions reset per generation; a status from an older generation ignored; desired state re-sent on connect |
| Wrap-around revisions | ordering still correct across the uint32 boundary |
| `chooseEncoder(profile)` against recorded capabilities | a profile returning a size the encoder does not support |
| Rotation arithmetic over every (sensor × device) pair, plus unknown/boundary angles | oscillation near 45°; a flat device snapping to zero; the listener-to-`getRotation()` sense conversion |
| Protocol round-trip, truncated and oversized payloads, version mismatch both ways | a field written one way and read another; a new PC talking to an old tablet |

A test written from the same formula the code uses proves only that they agree
with each other. The arithmetic is anchored to reality by one recorded
measurement first, and it has now been taken: **back** camera, sensor
orientation 90, tablet at ROTATION_90 held normally — the picture arrived 180
degrees over where the textbook preview formula predicted upright. That is the
fixture the pure tests are written against.

The front camera has **not** been measured. Its expected value is a prediction
derived from the back-camera anchor, and the tests say so rather than implying
otherwise. If it proves wrong by eye, it is that expectation that moves — the
back-camera anchor does not.

**With hardware,** through the on-demand harness:

- Consent, real camera behaviour, and thermals.
- Physical rotation, which only a person can perform.
- `Screen → Camera → Screen`, specifically for the MediaProjection lifecycle:
  a projection token's reuse rules have tightened in recent Android releases
  and this sequence is where that bites.
- Camera-to-camera on this device, to record whether
  `getConcurrentCameraIds()` permits the pair and therefore which of the two
  orders in §4 applies here.

## 9. Code changes

| Area | Change |
|---|---|
| `Protocol.h` / `Protocol.kt` | replace the mirror request/status payloads with the layouts in §3 |
| `StatusBoard.h` | one desired mode + revision; applied block; drop the separate source/direction fields |
| `AppUi.cpp` | both rows write `Mode`; render applied; show reasons |
| `Main.cpp` | send whole desired state on change; accept status by revision |
| `ReverseCapture.kt` | apply a whole mode: placement, permission, source, encoder, with rollback |
| `MainActivity.kt` | own the placement moves and the permission prompt for a mode |
| `ReverseSource.kt` | rotation from the physical device orientation, with hysteresis; preflight separated from acquire |
| `ReverseCaptureService.kt` | the serialized transition executor |
| handshake | mirror-protocol version exchange |
| `ReverseRenderer.cpp` | already rotates; keep |

## 10. Out of scope

Portrait control mapping, Arabic text injection, the resource benchmark, and
Wi-Fi control remain where they are. They are listed in the decision document
and none of them is blocked by this work.

Four suggestions from review were considered and deliberately left out:

- **Adaptive quality** driven by bandwidth or temperature. A real feature, and a
  separate one. Adding a second thing that changes the profile while this
  document is about making the first one trustworthy would undo the point.
- **A capabilities exchange at connect**, letting the dashboard grey out
  profiles the tablet cannot encode. Genuinely useful, and deferred rather than
  rejected: it widens the protocol before the core has been proven on the
  device, and truthful applied-reporting already prevents the harm — a profile
  that cannot be met falls back and says so.
- **A checksum in the reserved bytes.** TCP already covers this.
- **Multiple tablets on one PC.** The connection manager rejects a second
  device at admission today, and changing that is a different project.
