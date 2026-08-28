# SuperClone Reverse Mode — Audit and Technical Decision Record

## Scope and assessment basis

This audit covers the current `reverse-foundation` worktree at commit `7071a8b`, including existing uncommitted implementation work. “Implemented” therefore means present in the inspected worktree, not necessarily committed, released, or fully validated.

The repository was read-only during this audit; I did not modify any files.

Assessment labels:

- **Confirmed**: directly established from the current code or documented device measurements.
- **Likely**: strong code-based inference requiring instrumentation to quantify.
- **Historical**: previously reproduced and partly or fully mitigated.

## Executive decisions

1. Make **1280×800 at 60 fps** the default interactive-control profile. Rename it accurately; it is not 720p.
2. Keep **1920×1080 at 30 fps** as the sharp/readability profile.
3. Retain the current “FHD max” mode only as an **experimental measured-cadence profile**, never as “1080p60.”
4. Fix portrait by **recreating the VirtualDisplay and encoder with rotated dimensions**. Mapping around pillarboxing is only an interim workaround.
5. Implement Arabic/Unicode initially through **clipboard-set plus paste**, with an optional SuperClone IME if the target-app pilot proves clipboard insertion insufficient.
6. Treat true FHD60 as a **hardware/codec boundary on this tablet**, not an optimization backlog item.
7. Do not implement AccessibilityService Wi-Fi control yet. Ship Wi-Fi as view-only with an explicit control-unavailable state; revisit accessibility control only if Wi-Fi-only interaction becomes a real product requirement.
8. Before expanding features, fix the state model, reconfiguration rollback, blocking control path, queue recovery, data races, and automated smoke diagnostics.

---

# 1. Implementation inventory

## 1.1 Feature status

| Area | Status | Current evidence | Work remaining |
|---|---|---|---|
| Forward tablet display on PC | **Done / known-good** | Existing forward architecture and known-good state are documented in [HANDOVER.md:24](<C:/New folder (3)/hostinger/Screen clone/docs/HANDOVER.md:24>). | Preserve through regression tests. |
| Reverse PC display on tablet | **Implemented** | MediaProjection capture, reverse TCP session, AVC decode, D3D rendering, and window presentation exist. | Stabilize state transitions, queues, retries, and reconfiguration. |
| Role-based forward/reverse sessions | **Implemented** | PC validates protocol hello, role, token, and AVC capability in [Protocol.cpp:98](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Protocol.cpp:98>). | Add request IDs, state revisions, stricter payload validation, and session epochs. |
| Pure reverse mode | **Implemented but fragile** | Forward encoding is suppressed while the mirror state says reverse is active in [Main.cpp:1053](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Main.cpp:1053>). | Make the gate depend on confirmed applied state, not a possibly stale status byte. |
| MediaProjection consent/service ownership | **Implemented** | A foreground service owns projection and reverse capture in [ReverseCaptureService.kt:52](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/ReverseCaptureService.kt:52>). | Add explicit permission-pending/applied/failed states and condition-based diagnostics. |
| Reverse encoder profiles | **Implemented in current worktree, incomplete semantics** | FHD30, FHD-max, and 1280×800/60 selection exist in [ReverseCapture.kt:488](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:488>). | Rename modes accurately; report applied size, actual cadence, fallback, encoder, and failure. |
| Hardware decode/render on PC | **Implemented** | Intel/D3D Media Foundation decode is attempted first in [ReverseVideoReceiver.cpp:40](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseVideoReceiver.cpp:40>). | Correct timing metadata; benchmark decoder, video processing, present, and readback separately. |
| Reverse loss recovery | **Partially implemented** | Sequence gaps cause decoder flushing and IDR requests in [ReverseVideoSink.cpp:243](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseVideoSink.cpp:243>). | Make both sides discard whole dependent GOPs instead of arbitrary access units. |
| Dashboard reverse statistics | **Implemented in current worktree** | Received/decoded/presented fps, bitrate, and dropped counts are passed to UI in [Main.cpp:688](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Main.cpp:688>). | Add queue age/depth, IDR latency, decoder waits, applied profile, state revision, and control health. |
| DRM/black-frame notification | **Implemented** | Near-black sampling and notice logic run in [ReverseRenderer.cpp:393](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseRenderer.cpp:393>). | Measure the synchronous readback cost and make it asynchronous or optional. |
| Landscape pointer control | **Implemented, incomplete** | Mouse messages are converted to tablet coordinates and sent to the control agent. | Fix edge mapping, hover, disconnect cancellation, bars/insets, scroll, buttons, and acknowledgements. |
| English keyboard control | **Partially implemented** | PC key/text events reach the Android agent. | Handle system-key paths, surrogate pairs, Unicode/Arabic, injection failure, and target focus. |
| Rotation detection | **Partially implemented** | PC polls Android display state using `dumpsys` in [ControlChannel.cpp:518](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ControlChannel.cpp:518>). | Replace polling with event-driven display metadata and rebuild the capture surface for portrait. |
| Portrait video/control | **Missing** | VirtualDisplay remains landscape-sized in [ReverseCapture.kt:290](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:290>). | Implement atomic rotated reconfiguration and transform validation. |
| Arabic/Unicode entry | **Missing** | The current KCM path explicitly cannot provide general Arabic insertion in [Server.java:340](<C:/New folder (3)/hostinger/Screen clone/ControlAgent/src/com/superclone/control/Server.java:340>). | Add clipboard/paste, then optional IME fallback. |
| Control over Wi-Fi without ADB | **Missing** | Current agent launch, forwarding, display polling, and cleanup all depend on ADB. | Keep view-only initially; assess accessibility fallback separately. |
| Control availability/safety UX | **Missing** | Control starts automatically; there is no independent enabled/available/degraded status. | Add a control toggle, device binding, status, and emergency release/cancel. |
| Automated tests | **Missing** | No unit, integration, instrumentation, protocol-golden, or state-machine test suite is present. | Build the layered test strategy below. |
| One-click smoke harness | **Missing** | The pending plan describes it but no coordinator or report pipeline exists in [2026-08-28-pending.md:34](<C:/New folder (3)/hostinger/Screen clone/docs/plans/2026-08-28-pending.md:34>). | Implement PC- and tablet-triggered entry points into one coordinator. |
| Resource/performance baseline | **Missing** | Existing measurements are useful point observations, not a repeatable benchmark. | Establish scenario baselines, thresholds, regression comparison, and long-run soak tests. |

The pending plan is already partly stale: it lists reverse statistics and keyboard control as unfinished, while both now exist in the current worktree. Planning status should be generated from verified code/test state rather than manually maintained checkboxes.

## 1.2 Confirmed and likely defect register

### P0 — state, lifecycle, and pipeline correctness

| Finding | Classification | Impact and evidence |
|---|---|---|
| Mirror state can remain active after a session disappears | **Confirmed** | `mirrorState` is primarily updated from received status messages. Reverse connection callbacks stop control and update the sink but do not reliably reset the authoritative mirror state. Forward encoding can consequently remain paused by [Main.cpp:1053](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Main.cpp:1053>) after reverse is no longer usable. |
| Failed profile reconfiguration destroys the working encoder first | **Confirmed** | Reconfiguration tears down the old encoder before building the requested one in [ReverseCapture.kt:222](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:222>). A failed build can leave `running`/service status active while no encoder is producing frames. |
| Profile and direction requests are fire-and-forget | **Confirmed** | PC clears pending requests and logs the new selection even when send fails in [Main.cpp:710](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Main.cpp:710>) and [Main.cpp:779](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Main.cpp:779>). There is no applied-state acknowledgement or revision. |
| UI controls can visually disagree with actual state | **Confirmed** | Radio synchronization only reacts when the external mirror state changes. A locally clicked request that fails can remain visually selected in [AppUi.cpp:360](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/AppUi.cpp:360>). |
| Cross-thread values have C++ data races | **Confirmed** | `liveControlStarted` and the selected device serial are read and written across callback/main threads without atomic or locked ownership around [Main.cpp:438](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Main.cpp:438>) and [Main.cpp:533](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Main.cpp:533>). |
| Control sends can freeze decode and presentation | **Confirmed design defect** | Renderer input callbacks execute through the reverse worker, while `ControlChannel::SendAll` performs a blocking socket `send()` under a mutex with no send timeout in [ControlChannel.cpp:469](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ControlChannel.cpp:469>). An ADB/socket stall can block the video pipeline. |
| Android queue dropping can preserve undecodable P-frames | **Confirmed design defect** | When the reverse video queue is full, an arbitrary non-IDR item can be removed while its dependent successors remain in [ReverseProtocolSession.kt:67](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/protocol/ReverseProtocolSession.kt:67>). This forces a PC sequence-gap flush and additional IDR recovery. |
| Applied profile may silently differ from the requested profile | **Confirmed** | The “720p60” path can fall back to 30 fps, while the FHD-max path deliberately bypasses the normal 60-fps support gate in [ReverseCapture.kt:521](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:521>). Neither result is surfaced to the user. |

### P1 — reliability and control correctness

| Finding | Classification | Impact and evidence |
|---|---|---|
| Reverse reconnect delay never returns to the fast baseline | **Confirmed** | Exponential backoff grows after failures but is not reset after a healthy reverse session in [ReverseConnectionManager.kt:49](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/connection/ReverseConnectionManager.kt:49>). Later isolated failures can therefore cost up to approximately eight seconds. |
| Control startup retries can hammer ADB | **Confirmed** | Failed control startup is retried from the main loop without a meaningful backoff in [Main.cpp:732](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Main.cpp:732>). |
| Rotation polling creates continuous process and USB churn | **Confirmed** | Every roughly 700 ms, the PC launches `dumpsys window displays` and another `dumpsys display` operation through ADB. This is unnecessary process creation and may compete with the media/control transport. |
| The control device is not securely bound to the media session | **Confirmed** | Control selects the first ADB device in `device` state in [ControlChannel.cpp:46](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ControlChannel.cpp:46>) rather than matching the protocol DeviceId/expected serial. Multiple devices can direct control to the wrong tablet. |
| Agent cleanup is best-effort and can leave an orphan | **Confirmed residual risk** | Startup enumerates and kills stale matching agents, but shutdown still depends on live ADB. If ADB disappears or the PC is terminated, the device-side process/socket can remain. |
| Early `ControlChannel::Start` failures do not follow one complete cleanup path | **Confirmed** | WSA and partial ADB/process resources are acquired over several early-return paths in [ControlChannel.cpp:360](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ControlChannel.cpp:360>). Centralized RAII cleanup is needed. |
| Agent injection failure is silently treated as success | **Confirmed** | Android input-injection boolean results are ignored; only exceptions are observed in [Server.java:227](<C:/New folder (3)/hostinger/Screen clone/ControlAgent/src/com/superclone/control/Server.java:227>). |
| Hover is effectively discarded | **Confirmed** | The agent ignores non-DOWN events before a gesture is active in [Server.java:271](<C:/New folder (3)/hostinger/Screen clone/ControlAgent/src/com/superclone/control/Server.java:271>), despite the PC emitting hover events. |
| A dropped control connection can leave an active gesture | **Confirmed** | Client disconnect closes the channel without synthesizing `UP` or `CANCEL`. The device can retain an inconsistent gesture state. |
| Pointer edge mapping has an off-by-one error | **Confirmed** | Normalized coordinates are multiplied by display width/height instead of `width - 1` and `height - 1` around [Server.java:248](<C:/New folder (3)/hostinger/Screen clone/ControlAgent/src/com/superclone/control/Server.java:248>). Extreme-edge coordinates can be out of range. |
| Coordinates account for the PC destination rectangle, not inner Android bars/insets | **Confirmed limitation** | Mapping in [ReverseRenderer.cpp:503](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseRenderer.cpp:503>) cannot correctly target pillarboxed portrait content or device navigation insets. |
| Closing the reverse window does not keep it hidden | **Confirmed** | `WM_CLOSE` hides the window, but the next successful presentation shows it again through [ReverseRenderer.cpp:385](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseRenderer.cpp:385>). |
| Alt/system-key combinations are incomplete | **Confirmed** | The renderer processes ordinary key and character messages but not the complete `WM_SYSKEYDOWN`/`WM_SYSKEYUP` path in [ReverseRenderer.cpp:98](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseRenderer.cpp:98>). |
| Non-BMP Unicode characters are split incorrectly | **Confirmed** | `WM_CHAR` is forwarded one UTF-16 code unit at a time, with no surrogate-pair assembly. |
| Server shutdown has a detached-session race | **Likely concurrency defect** | Accepted handlers are detached, and the pending count is incremented inside the detached thread. `Stop()` can observe zero before that thread begins, allowing late work against an object being destroyed around [ConnectionManager.cpp:111](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/Connection/ConnectionManager.cpp:111>). Use joinable ownership or a task group. |

### P2 — timing, observability, and performance correctness

| Finding | Classification | Impact and evidence |
|---|---|---|
| Decoder timestamps are hard-coded to 60 fps | **Confirmed** | Media Foundation input frame rate and per-sample duration use 60-fps timing even for FHD30 and variable FHD-max in [ReverseVideoReceiver.cpp:166](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseVideoReceiver.cpp:166>) and [ReverseVideoReceiver.cpp:249](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseVideoReceiver.cpp:249>). |
| D3D video processor timing is hard-coded to 30 fps | **Confirmed** | Video processor source/destination timing is set to 30 in [ReverseRenderer.cpp:299](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseRenderer.cpp:299>), contradicting the decoder’s 60-fps metadata. |
| PC loss recovery can discard more data than necessary | **Confirmed policy, effect to measure** | The four-entry queue sometimes clears all pending frames and requests a new IDR in [ReverseVideoSink.cpp:278](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseVideoSink.cpp:278>). At 60 fps, four frames represent only about 67 ms. |
| Reverse worker priority is low and owns too much work | **Likely bottleneck** | One below-normal worker performs decoder waits, event polling, D3D video processing, presentation, DRM sampling, window messages, and control callbacks in [ReverseVideoSink.cpp:180](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseVideoSink.cpp:180>). |
| DRM sampling likely introduces periodic GPU synchronization | **Likely performance defect** | A full NV12 surface is copied to a staging resource and mapped on the CPU around every 150 ms in [ReverseRenderer.cpp:418](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseRenderer.cpp:418>). Measure before changing behavior. |
| Encoder teardown may block the Android UI thread | **Confirmed execution path; duration to measure** | Reconfiguration and stop join the drain thread and release codec/network resources from service/activity callbacks around [ReverseCapture.kt:325](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:325>). |
| An old encoder drain thread can outlive the teardown timeout | **Likely race** | The join is bounded, then stop state is reset and a new generation can start. A stalled old drain thread could interact with released or replaced state. |
| Protocol payload validation is too permissive | **Confirmed** | Mirror status accepts extra bytes and treats any non-zero value as active; Android mirror requests similarly accept weakly validated action/profile bytes. |
| Tray transport and FPS can be misleading in reverse mode | **Confirmed UI defect** | Tray text is based on forward-client information in [AppUi.cpp:371](<C:/New folder (3)/hostinger/Screen clone/WindowsServer/AppUi.cpp:371>), while server transport status is primarily updated from forward-session state. |

## 1.3 Manual-test flakiness attribution

| Failure family | Code/product problem | Test-method problem | Conclusion |
|---|---|---|---|
| MediaProjection consent appears inconsistently | No explicit `permission_pending → granted → capturing → first_frame` state machine; duplicate starts may return without an acknowledgement; requests arriving while the activity is paused can be rejected as stopped in [MainActivity.kt:373](<C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/MainActivity.kt:373>). | Fixed sleeps and blind ADB clicks can act on a late, stale, or absent system dialog. The user must perform the protected consent step. | **Mixed.** The dialog is inherently human-gated, but the apparent flakiness should be eliminated through explicit states and condition-based verification. |
| Stale/orphaned control agent and “address already in use” | Cleanup depends on ADB and lacks persistent run ownership/version/nonce. | Force-killing the PC or unplugging during cleanup naturally prevents the graceful stop path. | **Mixed.** Current `/proc` enumeration mitigates the known HarmonyOS `pkill -f` failure, but the harness must preflight and reconcile exact owned processes/sockets. |
| Reverse says active but no useful video exists | State is a loosely coupled status byte rather than confirmed capture/session/presentation state. Failed reconfiguration can leave the service “active.” Session loss does not always clear the PC gate. | Rapid direction/profile clicking can make the state transitions harder to interpret. | **Primarily code.** Manual timing exposes the defect but does not cause the underlying desynchronization. |
| Selected profile/direction seems wrong | Requests lack acknowledgements and UI rollback. | Testers may treat a selected radio button as proof of applied state. | **Primarily code/UX.** The harness must validate applied telemetry rather than control appearance. |
| Control lands incorrectly after rotation | Video remains landscape-sized and the transform does not model inner bars/insets. | Testing immediately during rotation can sample transient dimensions. | **Primarily code.** Add rotation stabilization/debounce and a calibration verification step. |

---

# 2. Technical decisions

## 2.1 Reverse quality profiles

### Decision

Expose three modes, but distinguish user intent and experimental capability:

1. **Control / Smooth — 1280×800, target 60 fps**
   - Default.
   - Best match for interactive pointer/keyboard use.
   - Rename from “720p60”; 1280×800 is a 16:10 800p output.

2. **Sharp — 1920×1080, target 30 fps**
   - Use for reading, presentations, static work, or small text.
   - Predictable cadence and lower encoder pressure than the experimental mode.

3. **Sharp / Max — 1920×1080, uncapped experimental**
   - Advanced option.
   - Show measured output fps, not a “60” promise.
   - Current observed behavior is approximately 36–52 fps depending on content/device state; this must remain a measured range rather than a guarantee.

Each mode must surface:

- Requested profile.
- Applied profile.
- Actual encoded dimensions and pixel aspect.
- Encoder name and hardware/software classification.
- Requested and measured fps.
- Bitrate.
- Whether fallback occurred.
- Reconfiguration error/rollback status.

### Rationale

The device has no discoverable AVC encoder that truthfully supports 1920×1080 at 60 fps. A nominal 60-fps configuration request that only produces around 48 fps adds queue variance and thermal load without creating reliable 60-Hz interaction. The existing measured 60-Hz success belongs to the lower 1280×800 resolution, as already recorded in [HANDOVER.md:253](<C:/New folder (3)/hostinger/Screen clone/docs/HANDOVER.md:253>).

## 2.2 Portrait orientation

### Decision

Recreate the VirtualDisplay and encoder using rotated output dimensions after orientation stabilizes.

For example:

- Landscape control profile: 1280×800.
- Portrait counterpart: 800×1280.
- FHD portrait counterpart: 1080×1920, if the codec advertises and sustains it; otherwise use the highest supported portrait size.

The Android implementation should:

1. Receive an orientation/display-size change.
2. Debounce it for approximately 300–500 ms.
3. Enter `RECONFIGURING`.
4. Build the new encoder and surface as a new generation.
5. Create or resize the VirtualDisplay with the rotated dimensions.
6. Wait for CSD and the first IDR.
7. Switch generations atomically.
8. Release the old generation.
9. Roll back to the previous working configuration if any step fails.

Expected user-visible interruption is approximately a fraction of a second to one second, depending on codec startup.

Android’s MediaProjection documentation confirms that VirtualDisplay width and height define the capture surface; on Android 12L+, mismatched content is uniformly scaled and centered, which explains the present pillarboxing rather than solving interaction mapping. [Android MediaProjection documentation](https://developer.android.com/media/grow/media-projection)

### Rejected primary alternative: mapping around pillarboxing

Mapping the cursor into the visible inner portrait rectangle can provide a temporary interaction workaround, but it does not solve:

- Wasted pixels and reduced effective portrait resolution.
- Device navigation and display cutout/inset variations.
- The inaccurate encoder/display aspect relationship.
- The profile/timing metadata.
- Future crop/window capture cases.

Implement inner-rectangle mapping as defensive logic, not as the portrait architecture.

## 2.3 Arabic and general Unicode input

### Decision

Implement a staged solution:

1. **Primary for the current locked tablet: clipboard-set plus paste**
   - Send an authenticated “set clipboard” command to the tablet application.
   - Use Android `ClipboardManager.setPrimaryClip`.
   - Ask the control agent to issue paste into the focused editor.
   - Transmit the whole Unicode string, not individual keyboard code points.
   - Do not read the existing clipboard.
   - Optionally clear sensitive content after a configurable delay.

2. **Fallback for editors that block or transform paste: optional SuperClone IME**
   - The IME uses `InputConnection.commitText` for direct Unicode insertion.
   - This is more reliable across Arabic, emoji, combining marks, and complex scripts.
   - It requires the user to enable/select a high-trust input method, so it should not be mandatory for basic control.

3. **Secondary convenience route: accessibility `ACTION_SET_TEXT`**
   - Useful for accessible editable nodes.
   - It may replace the complete field rather than insert at the caret unless selection is managed carefully.
   - It will not cover every custom editor, game, canvas, or WebView.

Android provides the required application clipboard and IME primitives through [ClipboardManager](https://developer.android.com/reference/android/content/ClipboardManager) and [InputConnection](https://developer.android.com/reference/android/view/inputmethod/InputConnection.html). Accessibility text actions are defined by [AccessibilityNodeInfo](https://developer.android.com/reference/android/view/accessibility/AccessibilityNodeInfo).

KCM synthesis should remain limited to physical-key semantics. It is not a clean general Arabic text-insertion mechanism.

## 2.4 True 1920×1080 at 60 fps

### Decision

Treat this as a hard wall for the current tablet and ordinary application path.

Confirmed facts:

- `ALL_CODECS` exposes only software AVC encoding for this requirement.
- The advertised capability rejects 1920×1080 at 60 fps.
- Requesting it anyway produces variable output below 60.
- Surface input is already the correct efficient capture path.
- HEVC was measured as slower in this environment.
- Lower resolution can deliver true 60-Hz behavior.

The Android Compatibility Definition requires third-party-visible codecs to be declared through the media codec APIs; depending on an undisclosed vendor encoder would be device-specific, unsupported, and unsuitable for a reliable product path. [Android 12 Compatibility Definition](https://source.android.com/static/docs/compatibility/12/android-12-cdd.pdf)

Byte-buffer input, color-format conversion, bitrate changes, or another AVC profile cannot create missing encode throughput. Reliable FHD60 would require one of:

- A different tablet/SoC with a declared hardware encoder.
- A privileged vendor API that is explicitly supported and distributable.
- External HDMI/video capture hardware.

Do not invest engineering time in presenting the current device’s experimental FHD-max mode as FHD60.

## 2.5 Wi-Fi control without ADB

### Decision

Do not implement it in the current stabilization phase.

An AccessibilityService can technically provide taps, scrolls, and segmented drag gestures using `dispatchGesture`, and an IME can provide text. Android officially supports gesture dispatch and continued strokes through the accessibility service API. [Android accessibility service guide](https://developer.android.com/guide/topics/ui/accessibility/service)

However, this route has meaningful trade-offs:

- High-trust user enablement.
- Lower raw-pointer fidelity.
- No natural hover/stylus/pressure parity.
- More difficult continuous-drag timing and cancellation.
- Variable compatibility with custom views.
- Huawei background-service and power-management risk.
- A second control implementation that must remain behaviorally aligned with the ADB agent.

Recommended product behavior now:

- USB/ADB: video plus full control.
- Wi-Fi: video, clearly labelled **View only — connect USB to control**.
- Surface control availability independently from video availability.

If Wi-Fi-only control becomes important, implement it as a later restricted mode: tap, scroll, basic drag, Back/Home, clipboard/IME text. Use serialized 33–66 ms gesture segments, move coalescing, explicit cancellation, and honest capability reporting.

---

# 3. Engineering and validation workflow

## 3.1 State architecture required before further expansion

Replace the loosely coupled booleans and status byte with one reducer-driven model:

```text
desiredDirection
desiredProfile
requestId
stateRevision
sessionEpoch
permissionState
captureState
reverseTransportState
decoderState
presentationState
controlState
appliedProfile
lastFailure
```

Example mirror lifecycle:

```text
STOPPED
  → START_REQUESTED
  → WAITING_FOR_ACTIVITY
  → WAITING_FOR_CONSENT
  → STARTING_CAPTURE
  → WAITING_FOR_REVERSE_SESSION
  → WAITING_FOR_KEYFRAME
  → PRESENTING
  → RECONFIGURING
  → STOPPING
  → STOPPED / FAILED
```

The PC may pause forward encoding only after receiving an applied revision that reaches `PRESENTING`. Any loss of forward status ownership, reverse session, capture service, or usable frame presentation must invalidate that revision and resume forward encoding.

## 3.2 Automated test layers

### Layer A — pure unit and golden-vector tests

Extract and test pure logic for:

- Protocol encode/decode and maximum lengths.
- Hello/token/role/action/profile validation.
- State reducer transitions and stale-revision rejection.
- Sequence-number wrap and gap handling.
- Queue/GOP discard policy.
- Profile/capability selection and fallback.
- Landscape/portrait/letterbox/inset transforms.
- UTF-16 surrogate assembly and UTF-8 transport.
- Control gesture state and disconnect cancellation.

Use shared binary golden vectors in C++, Kotlin, and Java so every implementation proves identical wire behavior.

Fuzz malformed:

- Lengths and fragmented frames.
- Unknown actions and profiles.
- Extra status bytes.
- Invalid roles/codecs.
- Oversized text.
- Sequence gaps, duplicates, and wrap-around.
- Stale state revisions and session epochs.

### Layer B — host integration tests

Use loopback fake tablet/PC peers to test:

- Fragmented TCP writes and reads.
- Delayed heartbeat and timeout.
- Burst delivery, loss, and disconnect.
- Same-role replacement and cross-device rejection.
- USB/Wi-Fi transport replacement.
- IDR request-to-arrival behavior.
- Control-socket stalls without blocking decoder/presentation.
- Stable-session reconnect-backoff reset.
- Stop while a newly accepted session is starting.

Decoder, renderer, ADB, and agent-launch behavior should sit behind injectable interfaces so failure paths can be tested without real hardware.

### Layer C — Android local and instrumentation tests

Use seams/fakes for projection and codec ownership to verify:

- Consent cancellation and grant transitions.
- Activity backgrounding.
- Foreground service lifetime.
- Duplicate start/stop requests.
- Reconfiguration success and rollback.
- Surface destruction during reverse mode.
- Configuration changes.
- Process/service restart.
- Rotation generation changes.

Instrumentation should wait for observable conditions rather than arbitrary sleeps. Android specifically recommends synchronized/idling-aware testing to avoid timing-dependent flakiness. [Android test stability guidance](https://developer.android.com/training/testing/instrumented-tests/stability), [Espresso idling resources](https://developer.android.com/training/testing/espresso/idling-resource)

### Layer D — hardware-in-the-loop smoke and soak tests

A real tablet is still required for:

- MediaProjection consent.
- Real codec capability and cadence.
- Huawei lifecycle behavior.
- USB forwarding.
- Input injection.
- Portrait rotation.
- DRM/secure-surface notification.
- Thermal and long-run stability.

## 3.3 Mandatory runtime invariants

The application and harness should assert:

1. One DeviceId per active PC session group.
2. At most one forward and one reverse role for that DeviceId.
3. Every state message carries a monotonic revision and session epoch.
4. A stale revision cannot change current state.
5. `PRESENTING` requires:
   - Forward control session alive.
   - Android capture active.
   - Reverse session alive.
   - Current generation CSD/IDR accepted.
   - Frames presented within the health deadline.
6. Forward encoding is paused only while the above condition is true.
7. Every media/control queue is bounded by count and maximum age.
8. Dropping a dependent video access unit invalidates the remainder of that GOP.
9. No P-frame is submitted after a sequence gap until new CSD plus IDR is accepted.
10. IDR request-to-arrival stays below a defined threshold, initially 500 ms.
11. Applied profile matches the displayed UI profile and telemetry.
12. Failed reconfiguration returns to the previous working generation.
13. Control agent version/hash/run nonce matches the expected PC build.
14. Exactly one owned control agent and ADB forward exist.
15. Every injected `DOWN` ends with one `UP` or `CANCEL`, including disconnect.
16. Landscape and portrait corner/center mappings are within one pixel after rounding.
17. Stop removes capture, VirtualDisplay, codec, reverse socket, owned agent, and owned forward.
18. Heartbeat gaps remain comfortably below the three-second disconnect threshold.
19. No resource count grows continuously during a 30-minute soak.

## 3.4 Logging and observability

Every event should carry:

- `runId`
- `stepId`
- `deviceId` or redacted identifier
- `sessionEpoch`
- `stateRevision`
- `generation`
- role and transport
- thread
- monotonic timestamp
- wall-clock timestamp
- severity
- component
- request/action ID

Add structured measurements for:

### Android encoder/network

- Requested and applied profile.
- Encoder name and capability decision.
- Codec configuration/start duration.
- Output fps and bitrate.
- Keyframe/CSD times.
- Queue count and oldest age.
- Drop reason and dropped GOP count.
- Socket-write start/end duration.
- Reconfiguration and rollback result.
- Device thermal status.

### PC receive/decode/render

- Received sequence/generation.
- PC queue depth, oldest age, and high-water mark.
- Drop reason.
- Gap detection.
- IDR request and arrival timestamps.
- `NeedInput` wait duration.
- Decoder feed and output-drain duration.
- D3D processing duration.
- `Present` duration.
- DRM copy/map duration.
- Presented fps and frame age.

### Control

- ADB command and duration.
- Agent version/hash/nonce.
- Control queue depth.
- Coalesced/dropped motion counts.
- Send latency.
- Injection acknowledgement and boolean result.
- Display/orientation update.
- Synthetic cancel on disconnect.

## 3.5 On-demand smoke harness

### Architecture

Use one PC-side coordinator with two entry points:

- A PC UI button or CLI command.
- A tablet “Run diagnostics” request sent over the forward session.

Both triggers start the same state machine. The tablet must not independently execute a competing test sequence. If no coordinator is connected, it should report that diagnostics require the PC.

### Test sequence

1. **Preflight**
   - Identify exact tablet serial and protocol DeviceId.
   - Verify build/version/hash compatibility.
   - Enumerate existing owned ADB forwards and control agents.
   - Reconcile stale owned resources.
   - Record codec/display/network capabilities.

2. **Forward connection**
   - Verify hello/authentication.
   - Verify heartbeat.
   - Confirm forward frames and baseline fps.

3. **Pen/touch human check**
   - Prompt: “Draw the displayed spiral and press Confirm.”
   - Record confirmation and optional screenshot.
   - Do not mark pass solely because the prompt was dismissed.

4. **Reverse consent**
   - Send the start request.
   - Pause in `WAITING_FOR_CONSENT`.
   - Prompt the user to tap Android’s system **Allow** button.
   - Verify foreground service, reverse connection, CSD, IDR, decode, and first presented frame.

5. **Profile matrix**
   - Run Control/Smooth, Sharp, and experimental Sharp/Max.
   - Verify applied dimensions and measured cadence.
   - Record fallback instead of treating it as the requested profile.

6. **Control**
   - Tap nine calibration points.
   - Drag, cancel, scroll, Back/Home.
   - English text.
   - Arabic/Unicode test once implemented.
   - Confirm injection acknowledgements.

7. **Rotation**
   - Prompt the user to rotate portrait.
   - Verify display update, reconfiguration, swapped dimensions, first-frame deadline, and calibration.
   - Repeat for landscape.

8. **Transport/recovery**
   - Switch between allowed transports.
   - Prompt for cable removal/reconnection where required.
   - Verify state invalidation, forward recovery, reconnect delay, and no stale agent/session.

9. **DRM notice**
   - Prefer a controlled synthetic black-frame diagnostic.
   - Do not depend on a third-party DRM application for every smoke run.

10. **Teardown**
    - Stop reverse capture.
    - Verify forward resumes.
    - Remove only resources owned by this run.
    - Verify there is no agent, forward, service, capture, or active gesture left.

### Human-action protocol

Each physical step must provide:

- Exact action requested.
- Why automation cannot perform it.
- Timeout.
- Retry, Skip, and Abort choices.
- Observable completion condition.
- Automated post-action verification.

No fixed-delay “assume success” transitions are acceptable.

### Aggregate report

Continue after independent failures where safe. Dependent steps should be marked `SKIPPED_PREREQUISITE`, not reported as additional failures.

A single run directory should contain:

```text
diagnostics/<run-id>/
  events.ndjson
  server.log
  android-logcat.txt
  control-agent.log
  performance.csv
  environment.json
  report.json
  report.html
  screenshots/
  optional-trace/
```

The final report should summarize:

- Passed, failed, skipped, and not-run steps.
- First causal failure per feature.
- Secondary symptoms linked to that failure.
- Expected versus measured thresholds.
- Profile and transport matrix.
- Resource regressions.
- Raw artifact references.
- Cleanup verification.

Android instrumentation can be launched and collected through the supported command-line runner rather than custom process scraping. [Android command-line test documentation](https://developer.android.com/studio/test/command-line)

---

# 4. Performance and stability

## 4.1 Expected resource behavior

| Scenario | Expected resource profile | Current concerns |
|---|---|---|
| Idle | Small persistent RAM/GPU allocation; very low CPU. | Reverse worker wakes on a short interval even when no frames exist; decoder/D3D objects may remain allocated. |
| Forward only | Intel Quick Sync video encoding and some GPU copy/processing; low PC CPU. | Existing measurements report roughly 2–3 ms QSV work, but this needs repeatable baseline confirmation in [HANDOVER.md:184](<C:/New folder (3)/hostinger/Screen clone/docs/HANDOVER.md:184>). |
| Reverse video only | Intel hardware decode, D3D video processing/presentation, network copies; forward encoding paused. | Decoder timing mismatch, four-frame queue, below-normal combined worker, periodic full-frame DRM readback. |
| Reverse plus control | Same video cost plus normally trivial input traffic. | Blocking control sends and frequent `dumpsys` processes can disturb frame timing and USB scheduling. |
| Experimental simultaneous encode/decode | Higher Video Encode + Video Decode/Processing utilization. | Not a normal production state because pure reverse intentionally pauses forward encoding; use only as a diagnostic stress case. |
| Long-running session | Stable RAM, handles, threads, queues, and reconnect behavior. | Old drain thread, detached session handler, failed cleanup, and reconnect-backoff issues could accumulate or lengthen recovery. |

## 4.2 Main burst and stall candidates

Ordered by probability and impact:

1. **Blocking control send on the reverse video worker — confirmed architecture**
   - Fix by moving control to a dedicated bounded queue/thread.
   - Coalesce pointer moves.
   - Set socket timeouts.
   - Never block decode/present on control.

2. **Two ADB `dumpsys` subprocesses every ~700 ms — confirmed**
   - Replace with display/orientation messages from the Android app or agent.
   - Retain a slow diagnostic poll only as a fallback.

3. **Dependency-unaware Android video dropping — confirmed**
   - On any dependent-frame drop, discard through the next IDR and request a fresh one.
   - Prefer queue age limits over only item count.

4. **PC four-access-unit recovery policy — confirmed**
   - Record age/depth first.
   - Preserve a newest complete CSD+IDR boundary when available.
   - Avoid repeatedly flushing and requesting IDRs during bursts.

5. **Synchronous DRM staging readback — likely**
   - Instrument GPU copy/map duration and correlate with presentation spikes.
   - If confirmed, sample a tiny downscaled luminance surface asynchronously or move detection to a non-critical cadence/thread.

6. **Media Foundation event polling and 100 ms input wait — confirmed mechanism**
   - The decoder path polls async events with short sleeps and may wait up to 100 ms for input acceptance.
   - Move to callback/event-driven scheduling or isolate it from socket/renderer/control ownership.

7. **Codec/service teardown on Android UI callbacks — confirmed path**
   - Serialize encoder generations on a dedicated lifecycle executor.
   - Keep UI/service callbacks non-blocking.

## 4.3 Benchmark design

### Controlled setup

- AC power and fixed Windows power mode.
- Same tablet battery/thermal starting band.
- NVIDIA remains disabled, matching the validated architecture in [HANDOVER.md:173](<C:/New folder (3)/hostinger/Screen clone/docs/HANDOVER.md:173>).
- Close known background noise.
- Use fixed visual workloads:
  - Static text.
  - Scrolling text.
  - Full-screen motion.
  - Mixed UI interaction.
- Warm up for 60 seconds.
- Measure for 120 seconds.
- Run three repetitions per scenario/profile.
- Add a 30-minute soak for the default reverse/control profile.

### Windows measurements at 1 Hz

- Process CPU, normalized by logical processor count.
- Private bytes and private working set.
- Handle and thread counts.
- I/O bytes/sec.
- Per-process GPU engine utilization:
  - Video Decode
  - Video Encode
  - Video Processing/3D
  - Copy
- Shared and dedicated GPU memory.
- Reverse receive/decode/present fps.
- Bitrate.
- Queue depth/age.
- Drops and IDR recovery latency.
- Control latency.

Report median, p95, maximum, and regression from baseline.

Use ETW/WPR or PIX only after normal counters identify the failing scenario. ETW is suitable for correlated system/component events, while PIX timing captures can identify GPU queue and execution timing. [Microsoft ETW guidance](https://learn.microsoft.com/en-us/windows-hardware/test/weg/instrumenting-your-code-with-etw), [Microsoft PIX timing captures](https://learn.microsoft.com/en-us/windows/win32/direct3dtools/pix/articles/timing-captures/pix-timing-captures)

### Android measurements

- Encoder output cadence and bitrate.
- Codec input/output queue time.
- Socket-write latency.
- Process CPU and memory.
- Thermal status and throttling.
- SurfaceFlinger/display cadence where available.
- Battery current only as comparative context.
- Perfetto trace for scenarios with unexplained stalls.

## 4.4 Prioritized implementation roadmap

| Priority | Change | Value | Effort |
|---|---|---:|---:|
| P0 | Introduce desired/applied state reducer, request IDs, state revisions, session epochs, and disconnect invalidation | Critical | Medium |
| P0 | Make profile reconfiguration transactional with rollback | Critical | Medium |
| P0 | Move control I/O off the decode/render worker; add bounded/coalescing queue and timeouts | Critical | Medium |
| P0 | Fix C++ cross-thread ownership/data races | High | Low |
| P0 | Make queue dropping GOP-aware on both endpoints and add IDR-latency telemetry | High | Medium |
| P1 | Replace 700 ms `dumpsys` polling with event-driven Android display updates | High | Low–Medium |
| P1 | Reset reverse reconnect backoff after a stable session; add control-start retry backoff | High | Low |
| P1 | Bind ADB serial to protocol DeviceId; version/hash/nonce the control agent | High | Medium |
| P1 | Fix agent cancellation, hover, boundary mapping, acknowledgements, and injection results | High | Low–Medium |
| P1 | Correct Media Foundation and D3D timing from the applied profile/actual timestamps | Medium–High | Low |
| P1 | Implement rotated VirtualDisplay/encoder generations | High | Medium |
| P1 | Add applied-profile and independent control-status UX | Medium–High | Low |
| P1 | Build automated tests and the unified hardware smoke harness | High | Medium–High |
| P1 | Establish benchmark and soak baselines | High | Medium |
| P2 | Make DRM sampling asynchronous after measurement confirms its cost | Medium | Low–Medium |
| P2 | Add clipboard/paste Unicode path and pilot across target apps | Medium–High | Medium |
| P2 | Add optional IME if the clipboard pilot demonstrates a real gap | Medium | Medium–High |
| P2 | AccessibilityService Wi-Fi control | Conditional | High / high support risk |
| Not actionable | “Optimize” current tablet into reliable FHD60 | None | Hardware change required |

## Final readiness judgment

The reverse feature is beyond proof-of-concept: the end-to-end video path, profile selection, basic dashboard telemetry, landscape pointer control, and English keyboard path exist. It is not yet production-reliable.

The release-blocking issue is not raw video quality. It is the absence of one authoritative, acknowledged state model across the PC, Android activity/service, reverse session, encoder, decoder, presentation, and control agent. That gap explains the most dangerous behaviors: forward remaining paused, UI claiming an unapplied profile, capture marked active without an encoder, and manual tests producing contradictory results.

The correct next milestone is therefore **reverse stabilization and diagnostics**, comprising the P0 items plus the condition-driven smoke harness. Portrait, Arabic, and broader control should be built only on top of that foundation.