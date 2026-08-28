# SuperClone — Reverse & Control Audit + Decision Document
Branch: `reverse-foundation`. Prepared for Omar as the single "what next" document.
Scope: WindowsServer reverse/control (ReverseVideoSink/Receiver/Renderer, ControlChannel,
Protocol, Main, AppUi, Connection/*), AndroidClient (ReverseCapture/Service, MainActivity,
protocol/*, connection/*), ControlAgent/.

All recommendations are grounded in the measured hardware facts (Intel HD 530 Gen9 on the
PC; HarmonyOS/Android 12 tablet with **software-only AVC encoders**, no HW encoder, no HEVC).
"Confirmed" = shown in code. "Inference" = reasoned but not yet measured on the device.

================================================================================
## 1. INVENTORY: done / missing / bugs
================================================================================

### 1.1 Feature state table
| Feature | State | Key source (file:line) |
|---|---|---|
| Tablet→PC mirror (H.264 decode+present) | DONE | ReverseVideoSink.cpp, ReverseVideoReceiver.cpp |
| Hardware H.264 decoder on PC (Intel Gen9, unused by paused QSV encoder) | DONE | ReverseVideoReceiver.cpp:40-92 |
| Drop-until-IDR / resume-boundary logic | DONE | ReverseVideoSink.cpp:244-314 |
| DRM near-black notice | DONE | ReverseRenderer.cpp:398-468 |
| Direction selector PC→Tablet / Tablet→PC over MSG_MIRROR_REQUEST/STATUS | DONE | AppUi.cpp:222-224, Main.cpp:768-774, MainActivity.kt:369-400 |
| Pure Tablet→PC (forward paused, tablet backgrounds) | DONE | Main.cpp:1039-1103 (mirrorState gate) |
| Wi-Fi self-heal / transport selector | DONE | ConnectionManager.cpp:142-162, AppUi.cpp:214-217 |
| PC-side control agent (mouse landscape, keyboard EN, rotation tracking) | PARTIAL (landscape only; no portrait; no Unicode text) | ControlChannel.cpp, InjectorCore.java, Server.java |
| Mouse control landscape end-to-end | DONE | ControlChannel.cpp:430-449 + Server.java:248-316 |
| Keyboard — non-printable + Ctrl/Alt combos as keyCodes | DONE | ReverseRenderer.cpp:98-134 → Server.java:229-245 |
| Keyboard — printable text (ASCII/Latin) as TYPE_TEXT | DONE | ReverseRenderer.cpp:124-134 → Server.java:345-366 |
| **Dashboard reverse live stats** | DONE-in-code, UNVERIFIED | AppUi.cpp:158-177, StatusBoard.h:20-21, Main.cpp:689-708 |
| **Mirror quality 3-way selector (FHD30 / FHD-max / 720p60) honoring the choice** | BROKEN (see B1/B2) | AppUi.cpp:312-320, Main.cpp:717, ReverseCapture.kt:424-502 |
| **K2 Arabic/Unicode keyboard** | MISSING | Server.java:60-61,344 (skip path documented) |
| **K1b/portrait control** | MISSING (deferred) | ReverseCapture.kt:235-244 fixed-size VirtualDisplay |
| **Resource benchmark (CPU/GPU/RAM per scenario)** | MISSING (pending) | — |
| **On-demand smoke-test harness (dashboard + tablet trigger)** | MISSING (final phase) | — |

### 1.2 Bugs, fragilities, and likely defects (cite file:line)
- **B1 — Profile switch tears the mirror down (CONFIRMED).** PC sends
  `MSG_MIRROR_REQUEST` action=2 while mirroring (Main.cpp:717, `SendMirrorRequest(2, prof)`).
  The tablet's forward-session handler routes every action≠1 to STOP
  (MainActivity.kt:369-400; `else -> service.stopCapture(...)`). So clicking "FHD max" or
  "720p 60" while mirroring kills the running mirror and forces a re-consent. The whole
  reconfigure-without-reconsent path (StatusBoard.h:43-46) is dead.
- **B2 — The 3 profiles can never be honored, independent of B1 (CONFIRMED + HARD FACT).**
  `ReverseCapture.chooseEncoder` (ReverseCapture.kt:424-502) only tries frame rates {60,30}
  and returns the FIRST size that matches. On this tablet 2456×1600 and 1920×1200 are
  unsupported by the software encoders; 1920×1080@60 is unsupported
  (`areSizeAndRateSupported(60)=false`), so it returns **1920×1080@30** every time.
  Consequences: (a) "FHD max ~48-52" is physically unreachable by the current selection
  loop (it never requests 48-52, only 60 or 30); (b) "720p 60" is unreachable because
  1920×1080@30 matches first and is returned before the 1280×720 entry is ever reached.
  **The mirror is effectively locked at 1920×1080@30 regardless of the selector.** This is
  the single biggest disconnect between the UI and reality.
- **B3 — Control agent ignores `dumpsys` parse risk / no recreate of VirtualDisplay on
  rotation (CONFIRMED, root of portrait bug).** `ControlChannel::QueryDisplaySize`
  (ControlChannel.cpp:89-142) reads the live rotated size and feeds it to the agent as the
  normalized→pixel map; but the *video* side (ReverseCapture.kt:235-244) creates a
  `VirtualDisplay` at the encoder-chosen fixed size (1920×1080) with `AUTO_MIRROR`. In
  portrait the real display (e.g. 1600×2560) is pillarboxed inside 1920×1080, so the window's
  letterbox maps to 1920×1080 while the agent maps normalized coords to the full 1600×2560
  display → portrait taps land off by the pillarbox margin. Landscape is 1:1, hence works.
  Fix lives on the Android side (recreate VirtualDisplay at rotated size), not in the PC code.
- **B4 — Per-frame VideoProcessor view allocation (LIKELY perf bug).** `ReverseRenderer::
  PresentNv12` (ReverseRenderer.cpp:332-341) calls `CreateVideoProcessorInputView` +
  `CreateVideoProcessorOutputView` on **every frame**, then releases them. That is two COM
  object alloc/free per presented frame (~30-60/s) on the Gen9 GPU context, plus a
  `CopySubresourceRegion`+`Map` for the DRM near-black sample every 150 ms
  (Renderer.cpp:398-453) that stalls the worker. Both add jitter that reads as frame-drop
  bursts. Caching the views keyed on (sourceW,sourceH,clientW,clientH) removes the churn.
- **B5 — Reverse decode worker runs BELOW_NORMAL while present is vsync-free (INFERENCE).**
  `ReverseVideoSink::WorkerLoop` sets `THREAD_PRIORITY_BELOW_NORMAL`
  (ReverseVideoSink.cpp:187) and `Present(0,0)` (no vsync). With `MAX_QUEUED_AUS = 4`
  (ReverseVideoSink.h:72) the socket thread drops AUs the moment 4 are buffered; any USB/adb
  micro-burst (the link is bursty per HANDOVER §5) overflows the 4-deep queue and drops
  whole frames. This is the most probable source of the "occasional frame-drop bursts".
- **B6 — Alt+Key double-injects (CONFIRMED code path).** `ReverseRenderer::WM_KEYDOWN`
  sends a keyCode when `combo` (Ctrl or Alt held) is true (Renderer.cpp:110-112). For
  Alt+Letter, `WM_CHAR` still fires with the composed character (e.g. Alt+E → 'é', ≥0x20) and
  is sent as TYPE_TEXT (Renderer.cpp:124-134). Result: one physical Alt+combo injects BOTH a
  keyCode and a text character. Ctrl+Letter is safe (WM_CHAR yields a <0x20 control byte,
  dropped at line 131). Plain letters/digits/Shift are correct.
- **B7 — Consent race when PC requests mirror while app not foreground (CONFIRMED).**
  `MainActivity.onMirrorRequest` returns early and reports status 0 if `!activityResumed`
  (MainActivity.kt:381-384). If the PC issues "Tablet→PC" while the app is backgrounded for
  any reason, the mirror silently fails and the dashboard radio snaps back. The fix is to
  `bringActivityToForeground()` before testing `activityResumed`, mirroring the
  `start==1` branch at lines 385-389.
- **B8 — Orphaned control agent on abnormal exit (mitigated, residual risk).** `ControlChannel::
  Stop()` kills the device-side `app_process` (ControlChannel.cpp:421-426) and `LaunchAgent`
  pre-kills stale instances (210-214). But a *hard* PC crash (no WM_CLOSE → kQuitMsg) leaves
  the agent running; the next `LaunchAgent` cleans it, so it self-heals but is not zero-risk.
  This matches the brief's "orphaned agents" class; it is the **test method**, not a code
  fault, that usually leaves orphans in manual poke-testing (killing the exe via Task
  Manager).
- **B9 — State desync on forward-session loss during mirror (INFERENCE).** The reverse session
  is independent (ReverseConnectionManager), but `mirrorState` is only cleared by the tablet's
  MSG_MIRROR_STATUS handler (Main.cpp:513-519). If the forward session drops while mirroring,
  the PC keeps mirroring and the control channel stays up (good), but `liveControl` is keyed
  only on `reverseConnected`; a reverse reconnect re-runs the lazy start (721-738) which is
  correct. No hard desync found, but the two `mirrorState` writers (PC request vs tablet
  status) can briefly disagree; the AppUi `g_LastMirrorRadio` guard (AppUi.cpp:351-356)
  prevents UI fl! but a PC-initiated stop racing a tablet-initiated stop is unverified.

### 1.3 Test-method vs code-caused failures (as asked)
| Failure mode | Cause | Owner |
|---|---|---|
| Orphaned agent after crash | Test method (Task-Kill the exe) | method — use tray Quit / kQuitMsg |
| Consent race (mirror won't start from PC) | Code (B7) + manual timing | code |
| Portrait control off | Code (B3) | code |
| Profile click kills mirror | Code (B1) | code |
| "Mirror quality does nothing" | Code (B2 + dead wiring) | code |
| Burst frame drops | Code (B4/B5) + bursty USB | code (mostly) |

================================================================================
## 2. OPEN DECISIONS (recommend, with tradeoff)
================================================================================

### D1 — Mirror quality profiles: is the 3-way selector the right model?
**Recommendation: keep THREE buttons but make them REAL, and change the semantics.**
- Today the selector is non-functional (B1/B2). Two fixes are required and cheap:
  1. Handle `action==2` on the tablet as "reconfigure" (rebuild encoder at new size/fps)
     instead of stop (MainActivity.kt:369-400), OR simpler: on profile change, **stop and
     restart** capture with the new `chooseEncoder` input. Because re-consent is NOT required
     for MediaProjection once granted (the token survives), a stop/restart is acceptable and
     avoids a second consent dialog.
  2. Make `chooseEncoder` take the profile: profile 0 = largest size@30; profile 1 = largest
     size but **attempt 48-52 fps** (request `operatingRate` 52, accept achievable 36-52 —
     this IS reachable per the brief's measured "36..52 fps" at 1080p); profile 2 = 1280×720@60
     (reachable). This requires enumerating 1280×720 before returning, and for profile 1
     trying 52 first, falling to 30.
- Better **default**: **FHD30 (profile 0)**. Rationale grounded in facts: 1080p@30 is the
  only size the software encoder reliably sustains; it is the safest "always works" mirror.
  Make it the boot default (already `mirrorProfile=0`). Offer FHD-max as the "smoother if your
  content is calm" option and 720p60 for fast motion / low bitrate. Do NOT default to FHD-max:
  the software encoder at 48-52fps will thermal-throttle on the MatePad within minutes
  (HANDOVER notes 30-min thermal was a gating item; software encode at high fps is the
  hottest thing on this device).
- Verdict: 3-way model is fine; the *implementation* is what's broken. Value: high, effort: low.

### D2 — Portrait control: recreate VirtualDisplay, or map around the pillarbox?
**Recommendation: recreate the VirtualDisplay at the rotated size (the cleaner, correct fix).**
- Mapping around the pillarbox (compute the box in the PC window AND in the agent, then
  de-pillarbox normalized coords) is fragile: the pillarbox offset depends on aspect ratio,
  density, and the exact `AUTO_MIRROR` scaling, and breaks the moment the window is resized
  or the display aspect changes. It also desyncs the *video* (still pillarboxed, ugly).
- Recreating the VirtualDisplay at the live rotated size (e.g. 1600×2560 in portrait) makes
  the video 1:1 with the real display AND makes the control mapping trivially correct, the
  same way landscape already works. The RotationPoller already knows the rotated size
  (ControlChannel.cpp:518-539) — extend it to also tell the tablet to recreate the
  VirtualDisplay (new `ReverseCapture` API: `recreate(displayW,displayH)` that releases and
  re-creates the VirtualDisplay + surface, keeping the same encoder if the size is
  codec-supported, else re-creating the encoder too).
- Cost: one `VirtualDisplay` teardown/recreate on each rotation; a few hundred ms of black
  during the turn. Benefit: portrait control correct, video not pillarboxed. This is the
  brief's own deferred item #4; do it. Value: high (it's a stated requirement), effort: medium.
- Caveat (inference, must measure): recreating at 1600×2560 (portrait) must still pass
  `areSizeAndRateSupported` on the software encoder; if it doesn't, fall back to the largest
  supported rotated size and pillarbox only as a last resort.

### D3 — Arabic/Unicode keyboard: clipboard-paste vs IME vs KeyCharacterMap
**Recommendation: clipboard-paste via the existing tablet app is the ONLY reliable route on
this locked device; KeyCharacterMap (current) is documented to skip Arabic (Server.java:344).**
- KeyCharacterMap cannot produce Arabic/Hebrew/CJK — confirmed by the code's own skip path.
- IME injection (`InputMethodManager` from the agent) is unreliable without a focused editable
  field and requires the agent to be an IME or to drive one; on a locked HarmonyOS tablet
  this is fragile and out of process.
- **Cleanest reliable route: clipboard + paste.** The PC already owns the text (it arrives via
  `WM_CHAR` → `SetTextSink` → `SendText` → `TYPE_TEXT`). Instead of synthesizing key events,
  have the tablet app put the string on the clipboard (`ClipboardManager`) and inject a
  `KeyEvent(KEYCODE_PASTE)` (or a focused-field paste) — or, better, paste directly into the
  foreground editable via the agent using `InputConnection.commitText` when an editor is
  focused. For the common case (typing into a text box on the tablet from the PC keyboard),
  `commitText` through the focused `InputConnection` is the correct, Unicode-safe path.
- Practical design: keep TYPE_TEXT for ASCII/Latin (fast, already works), and add a TYPE_TEXT_UNICODE
  command that, on the tablet, calls `InputConnection.commitText(text, 1)` if an editor is
  focused, else falls back to clipboard-set + KEYCODE_PASTE. This needs a small shim in the
  ControlAgent (it already has the binder to the app) or a broadcast to the app.
- Tradeoff: clipboard route won't work in apps that ignore paste/focus; `commitText` needs a
  focused field (true for 95% of typing). Acceptable. Value: high (stated gap), effort: medium.

### D4 — Full HD @ true 60: hard wall or legit route?
**Recommendation: treat 1080p@60 as a HARD WALL on this tablet; do not spend effort here.**
- Evidence is conclusive and must not be re-argued: `MediaCodecList` exposes **only**
  `c2.android.avc.encoder` and `OMX.google.h264.encoder` (software), `areSizeAndRateSupported
  (1920×1080, 60) = false`, achievable 36..52 fps. No HW encoder, no HEVC. The PC decoder is
  not the limiter (it's hardware and unconstrained while forward encode is paused).
- "Legitimate routes" considered and rejected:
  - Different color format (e.g. RGB(OMX) vs YUV): only changes quality, not the rate ceiling.
  - Vendor codec name we missed: the probe (`ReverseCapture.runCapabilityProbeOnce`) enumerates
    ALL_CODECS and found none but the two software AVC ones; HEVC absent entirely.
  - Lowering to a size the encoder rates at 60: that IS 1280×800@60 / 1280×720@60 (already
    profile 2). So "true 60" only exists at ≤1280-wide. That's the real, reachable ceiling.
- Conclusion: **hard wall at 1080p60.** The 60fps the decoder *displays* is fine; the encoder
  cannot *produce* 1080p@60. Set expectations accordingly; the FHD-max profile should advertise
  "up to ~50fps", not 60.

### D5 — Control over Wi-Fi (no adb): accessibility-service fallback?
**Recommendation: DO IT, but as a clearly-labeled "best-effort, no root" fallback — it is worth
it because adb-over-Wi-Fi currently cannot carry control at all (only the video/forward
session uses Wi-Fi; the control agent needs `adb forward`, which requires a USB-connected adb).**
- Today control transport = `adb forward` (USB). Wi-Fi has no adb path for control, so PC-side
  control is USB-only. An AccessibilityService on the tablet can inject gestures/keys WITHOUT
  adb (it's the standard scrcpy-on-non-rooted-Wi-Fi path), at the cost of: (a) the user must
  enable the service in Settings (one-time consent, like the current MediaProjection consent);
  (b) it cannot inject at the `InputManager` shell-uid level, so some privileged events may be
  limited; (c) latency is higher than the app_process agent.
- Tradeoff: worth it because it unlocks the #1 usability gap (control without a cable). Effort:
  medium (new Service + binder + a Wi-Fi control socket path that reuses the existing
  `Server.java` command protocol over a TCP socket instead of `localabstract`). Keep the adb
  agent as the primary (lower latency, privileged) and the a11y service as the Wi-Fi fallback.
- Risk: HarmonyOS may restrict AccessibilityServices; must verify on the device. Value: high,
  effort: medium, risk: medium (device-specific).

================================================================================
## 3. BEST PRACTICES — stop the error-prone iteration
================================================================================
The current loop is: change → build → poke-test by hand → find a bug → repeat. This produced
B1, B2, B6, B7 precisely because nothing caught them before the device. Replace with:

### 3.1 Automated checks that run BEFORE the device (catch B1/B2/B6 at compile/CI time)
- **Protocol/UI contract test (unit, on PC).** A small harness that asserts every
  `MSG_MIRROR_REQUEST` action the PC can emit is handled by the tablet's state machine
  without a teardown. This alone would have caught B1. Encode the action table as data and
  assert each branch. Cheap, no device.
- **`chooseEncoder` pure-function test (unit, on PC or host JVM).** Feed it the tablet's
  probed capability list (the `SuperClone_Probe` log lines) and assert that for each of the 3
  profiles it returns a size/rate the encoder actually rates as supported. This catches B2
  deterministically and lets you tune the size list without a device.
- **Keyboard routing test (unit).** Simulate `WM_KEYDOWN`+`WM_CHAR` pairs for A, Shift+A,
  Ctrl+A, Alt+E, Esc, Space and assert the exact set of `SendKey`/`SendText` calls. Catches B6
  (Alt+E double-inject) in milliseconds.
- **Build-time invariant: every dashboard `kId*` has a `WM_COMMAND` handler and a StatusBoard
  field; every StatusBoard field the UI reads is written somewhere.** A static lint/grep
  check. Would have flagged the dead mirror-quality wiring.

### 3.2 Invariants to assert at runtime (log + assert)
- `MAX_QUEUED_AUS` drop counter vs decoded counter: if `dropped/decoded > X%` over 5s, log a
  WARN with the instantaneous queue depth and whether the decoder was async-starved
  (`WaitForInputCredit` timeouts). This is the frame-drop-burst signal (B5) made observable.
- Mirror profile actually delivered == profile requested (PC stores requested, tablet echoes
  negotiated size/fps in its stats line `ReverseCapture.drainLoop` log). Mismatch => bug.
- Control channel liveness: agent `READY_BYTE` seen within N attempts; if the agent dies, the
  PC must re-launch (already coded) and log it as ERROR, not silent.
- One agent process per device (the kill-stale logic) — assert via `ps` after launch.

### 3.3 Logging discipline (for the harness)
- Single aggregated log = PC stdout/stderr + `[agent]` lines (already forwarded,
  ControlChannel.cpp:260-273) + tablet logcat filtered to `SuperClone*` + `SuperClone_Probe`
  + `SuperClone_Reverse` + build warnings. Timestamps aligned (use a host clock or monotonic
  offsets). The harness in §3.4 collects all of these into one file.
- Add a structured `[test]` prefix for every assertion pass/fail so the harness can grep them.

### 3.4 The on-demand smoke-test harness (Omar's final-phase requirement)
Concrete design, triggerable from **both** the PC dashboard button AND a tablet UI button:
- **Transport:** PC dashboard button posts `Status().smokeRequest`; the existing StatusBoard→
  Main loop picks it up and launches `SmokeHarness` on the PC. Tablet button sends a control
  message over the existing reverse or forward session that the PC turns into the same launch.
  So one code path, two triggers.
- **Structure — a sequenced scenario list, each step = {action, expect, humanPrompt?}:**
  1. Server start + both listeners up (USB + Wi-Fi) — assert `ConnectionManager` state line.
  2. Forward drawing stream present (decode fps > 0) — assert video stats.
  3. Pen injection echoed (scripted DRAG, like `--test-control`) — assert tablet moved.
  4. Reverse mirror start (request from PC) — **WAIT for human: "Tap Allow on the tablet"**,
     then poll `mirrorState==1` up to T seconds; FAIL if timeout (catches B7).
  5. Reverse live stats sane (revFps>0, revMbits>0) — assert (covers pending item #1).
  6. PC control tap — assert agent `DOWN/UP` acknowledged (landscape).
  7. Transport selector switch (Auto/USB/Wi-Fi) — assert session re-admits under policy.
  8. Direction selector switch — assert mirror stop/start without re-consent for stop.
  9. DRM notice — feed a black frame, assert notice appears (unit-ish).
  10. Wi-Fi self-heal — kill+restart listener thread, assert recover log.
  11. Rotation — **WAIT for human: "Rotate the tablet"**, then assert control mapping still
      correct (portrait) — this gates D2.
  12. Teardown — assert no orphaned agent (`ps` on device via adb), no leaked sockets.
- **Human-in-the-loop:** any step with `humanPrompt` calls `PauseAndPrompt(text)`, blocks the
  sequence, shows the prompt on BOTH the PC window and a tablet dialog, waits for a "Done"
  tap/key, then verifies the resulting state before continuing. Exactly the
  Android-instrumentation pattern Omar asked for.
- **Output:** `smoke-report.txt` = per-step PASS/FAIL + the aggregated error log (§3.3). One
  view, knowable result. The harness is the acceptance gate for the whole feature set.

================================================================================
## 3.5 Why this stops the iteration
Every bug in §1.2 that is "code-caused" (B1,B2,B6,B7) is catchable by the §3.1 unit checks
with zero device time. The device is then used only for the things only the device can tell
you (real fps, thermal, portrait mapping, Wi-Fi a11y) — via the §3.4 harness that pauses for
exactly the human steps and verifies state, instead of hoping.

================================================================================
## 4. PERFORMANCE & STABILITY
================================================================================

### 4.1 Where the reverse frame-drop bursts come from (ranked by likelihood)
1. **Queue depth + bursty USB arrival (B5, CONFIRMED mechanism).** `MAX_QUEUED_AUS = 4`
   (ReverseVideoSink.h:72). The socket thread drops AUs at 5-deep; adb/USB delivers in bursts
   (HANDOVER §5: link is bursty, not smooth). At 30fps, 4 frames = 133 ms buffer — any burst
   >133 ms of encoded data drops whole frames. **Fix: raise `MAX_QUEUED_AUS` to ~8-10 AND/OR
   smooth arrival**, and log `m_Dropped` rate (ReverseVideoSink.cpp:140-150 already exposes it
   — surface it in the harness).
2. **Per-frame VP view churn (B4, LIKELY).** Two `CreateVideoProcessor*View` per frame
   (Renderer.cpp:332-341) + DRM `CopySubresourceRegion`+`Map` every 150 ms (398-453) stall the
   single worker. **Fix: cache views; do the DRM sample on a cadence that doesn't block present
   (e.g. every 500 ms, or on a copy).**
3. **Worker priority vs present rate (B5).** `THREAD_PRIORITY_BELOW_NORMAL` + vsync-free
   `Present(0,0)` can let the worker fall behind the decoder when the PC is busy with the
   forward hot-plug watchdog / adb. **Fix: normal priority for the reverse worker while
   mirroring (forward is paused, so no contention); measure.**
4. **Decoder async-credit starvation.** `WaitForInputCredit(100)` (Receiver.cpp:269-275) — if
   the HW decoder (bound to renderer device) is slow to return credits, `FeedAccessUnit` fails
   and the AU is dropped at the source. Less likely than (1) but observable via `decoderErrors`.

### 4.2 PC resource cost of SuperCloneServer.exe per scenario (how to measure; what to expect)
- Tool: Windows Performance Counters via `typeperf` or PerfMon, sampled at 1s for 60s each:
  `\Process(SuperCloneServer)\% Processor Time`, `\Process\Working Set`,
  `\GPU Engine(*)\Utilization` (or `nvidia`/`intel` GPU counters), `\Process\Handle Count`.
  Wrap in the harness as the "resource benchmark" pending item #3.
- Expected (inference, to be confirmed): 
  - **Idle:** ~0-1% CPU, ~80-120 MB RAM (window + listeners).
  - **Forward drawing:** ~3-8% CPU (capture+encode are GPU; encode 2-3 ms on QSV), GPU encode
    low, RAM stable. Matches HANDOVER §5 budget.
  - **Reverse mirror only:** CPU rises because the reverse decoder (HW H.264) + VideoProcessor
    + present run on the renderer device; Gen9 decode of 1080p30 is cheap (~3-5% CPU equiv),
    but the **software encoder on the TABLET** is the hotspot, not the PC. PC side is light.
  - **Control active:** adb forward + agent process on device; PC side near-zero CPU.
  - **All at once (forward + reverse + control):** PC CPU still modest (both encoders are GPU/
    the decoder is GPU); the real risk is the **tablet** thermal limit from simultaneous
    software-encode (reverse) + being a display sink. Measure tablet `thermal`/`cpu` too.
- Flag: if `Working Set` climbs over time → the per-frame VP view churn (B4) or a handle leak
  in the control channel (check Handle Count stability across a 30-min mirror).
- 30-min thermal gate (HANDOVER final gate #8): run the "all at once" scenario for 30 min and
  confirm fps doesn't collapse — the software encoder at FHD-max is the most likely failure.

### 4.3 Connection stability (consent / backgrounding / teardown interactions)
- **Consent:** mandatory per MediaProjection session (API 31). The code correctly surfaces the
  dialog (MainActivity.kt:385-389) but has the B7 race when PC-initiated while backgrounded.
  Fix B7 and the consent path is solid.
- **Backgrounding for pure Tablet→PC:** `mirrorActive` keeps the forward session alive across
  `surfaceDestroyed` (MainActivity.kt:409-428) — correct, and the PC pauses forward video
  (Main.cpp:1039-1103). Stable. Risk: if the user force-closes the app, the reverse
  `ReverseCaptureService` (foreground) keeps the projection; ensure `onDestroy` stops capture
  (ReverseCaptureService.kt:119-126 — present, good).
- **Teardown:** `Stop()` ordering in Main.cpp:1155-1162 is correct (gate→control→adb→conn→
  sink→injector). The only leak is a hard crash (B8). Mitigate by always quitting via tray/!
  kQuitMsg, and add a startup self-heal that kills any `scln-control` agent before launch
  (already in `LaunchAgent`).
- **Two-writer mirrorState:** PC request vs tablet status can briefly disagree; harmless due to
  AppUi guard but worth an assertion in the harness (step 8).

### 4.4 Ranked fixes (value vs effort/risk)
| Rank | Fix | Value | Effort | Risk | Notes |
|---|---|---|---|---|---|
| 1 | B2 + D1: make 3 profiles real (chooseEncoder+tablet action=2) | High | Low | Low | Unlocks the selector; default FHD30 |
| 2 | B5: raise MAX_QUEUED_AUS + surface drop rate in harness | High | Low | Low | Kills most burst drops |
| 3 | B4: cache VP views, move DRM sample off present path | High | Low | Low | Smoother, less GPU churn |
| 4 | D2: portrait VirtualDisplay recreate | High | Med | Med | Stated requirement |
| 5 | B7: fix consent race | High | Low | Low | PC-initiated mirror reliable |
| 6 | D3: Unicode keyboard via commitText/clipboard | High | Med | Med | Arabic gap closed |
| 7 | §3.1 unit checks (B1/B2/B6 contract) | High | Low | Low | Stops the iteration |
| 8 | §3.4 smoke harness | High | Med | Low | Acceptance gate |
| 9 | Pending #1 dashboard reverse stats verify | Med | Low | Low | Likely already done in code |
| 10 | Pending #3 resource benchmark | Med | Low | Low | Perf visibility |
| 11 | D5: Wi-Fi control via a11y service | High | Med | Med | Untethers control from USB |
| 12 | B6: Alt+Key double-inject | Low | Low | Low | Edge case |

### 4.5 Bottom line for Omar
- The reverse mirror and PC control **work in landscape**; the headline gaps are (a) the mirror
  **quality selector is fake** (locked at 1080p30) — fix B2/D1 first, (b) **portrait control**
  needs the VirtualDisplay recreate (D2), (c) **Arabic typing** needs the clipboard/commitText
  route (D3), (d) **burst drops** are a 4-deep queue + per-frame churn — cheap to fix (B4/B5).
- 1080p@60 is **impossible** on this tablet (D4) — set expectations; 720p60 is the real 60.
- Adopt the §3 checks so the next session catches these in CI, not on the device.
