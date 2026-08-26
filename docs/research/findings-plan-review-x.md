# Review: reverse-direction plan — adversarial read

Read HANDOVER.md, both research docs, and verified what could be verified externally (softcam repo fetched today; UnityCapture checked; app-capture-backend claims below are flagged where they rest on my training data, which predates today). Web search for current Zoom/Teams/Chrome capture backends returned junk results, so question 2 is answered from mechanism + prior evidence, with a cheap empirical test specified — which is itself my top criticism.

**Verdict:** architecture is mostly sound and the Win10 correction was handled honestly. The plan's fatal flaw is sequencing: it schedules ten days of plumbing before testing the one assumption that decides whether half the roadmap exists — and it silently dropped both research docs' explicit instruction to run a zero-code bake-off first.

---

## Criticisms, ranked by damage prevented

### 1. FATAL — the load-bearing assumption is tested last (Q1)

The plan validates "an unsigned DirectShow filter enumerates and delivers in current Zoom/Teams/Chrome on Win10" inside R3, after R0–R2 have consumed ~8 days building protocol, decode, and two Android sources for it. Both research documents independently said to smoke-test this *before writing code* (findings-x §6: "30 minutes… de-risks the entire feature"; codex §6: synthetic-source validation first). The plan kept their conclusions and dropped their sequencing.

Worse, the test costs nearly nothing **without vendoring anything**: OBS Virtual Camera on Windows *is* an unsigned DirectShow source filter registered in `CLSID_VideoInputDeviceCategory`. Installing OBS and pressing Start Virtual Camera produces the exact artifact R3 depends on — today, with zero lines of code. The day-zero test:

1. Install OBS → Start Virtual Camera.
2. Check enumeration **and frame delivery** in: Zoom desktop, new Teams, Chrome (with a real webcam present *and* disabled in Device Manager — these behave differently, see #3), OBS itself.
3. In parallel: `scrcpy --video-source=camera --camera-facing=front --no-audio --print-fps` and plain scrcpy screen mirror on the actual MatePad (see #7).
4. Decision gate: if Teams and Chrome both fail, the feature collapses to "Zoom+OBS coverage via a DShow filter, or OBS-as-host" — which re-scopes R3, possibly deletes R1/R2, and changes whether the project should run at all. Half a day buys this.

R0's protocol scaffolding is only worth building after that gate passes.

### 2. HIGH — Chrome probably cannot pass the R3 gate as written (Q2)

The plan gates on "at least Zoom + Chrome." Mechanism-wise Chrome is the *weakest* possible second pick. To the best of my knowledge (inferred, pre-Aug-2026 training data — must be settled by the day-zero test):

- **Chromium switched its Windows capture backend to Media Foundation as default around 2023**, keeping DirectShow only as a fallback when MF enumeration returns *zero* devices. Software DShow filters are not PnP cameras — they never appear in MF enumeration. Consequence: on a machine with any working webcam (a Precision 7720 commonly has one), a pure DShow filter is invisible to Chrome *by design*, and the fallback never triggers.
- **Zoom desktop** almost certainly still enumerates DirectShow — its entire third-party virtual-camera ecosystem (OBS vcam, DroidCam-class apps) runs through it. High confidence, still needs the test.
- **New Teams** is the genuine unknown: MF-centric, historically flaky with unsigned virtual cams, contradictory field reports. Medium-low confidence either way — which is precisely why it must be tested day zero, not discovered on day 14.

So the expected matrix is: OBS ✓, Zoom ✓, Teams ?, Chrome ✗(likely-with-webcam-present / ?-without). The plan picked the two strongest-and-weakest apps as its pass bar instead of the two most informative. Rewrite the gate after the day-zero test, with the webcam-present/webcam-absent distinction recorded.

### 3. HIGH — scrcpy is never mentioned, and it indicts R1/R2 (Q6)

Both research docs led with this; the plan omitted it entirely. Current scrcpy does screen mirroring *and* Android 12+ camera mirroring off this exact tablet over the existing adb, at 35–70ms, free, tonight. It cannot create a Windows camera device (its V4L2 output is Linux-only), but `scrcpy` window → OBS → Virtual Camera covers even that operationally.

Consequences the plan must answer in writing:

| Capability | scrcpy + OBS | Plan |
|---|---|---|
| Tablet screen on PC | yes | R1, 3–5 days |
| Tablet camera on PC | yes | R2, 2–3 days |
| System camera device | yes, via OBS running | R3, 4–6 days |

What genuinely survives: one-click integration, no OBS dependency, coexistence tuning with the drawing pipeline, and the shared protocol. That may be worth 12–18 days to Omar — but that's his call, and the plan makes it for him by omission. Run the bake-off (#1 step 3) before committing to anything past R0.

### 4. HIGH — "second concurrent session" contradicts known code (Q4)

Codex's research established from the tree: `ConnectionManager` owns **one active session; new connections replace it**, unknown message types kill the session, and the reader loop accepts only input/heartbeat/disconnect upstream. The plan waves this away as "accepted by the same existing listeners" — but making `role=REVERSE` a *second concurrent* session means restructuring connection lifecycle, heartbeat ownership, and preemption logic in the same component whose misbehavior regresses the pen path. That is not "zero new firewall surface" fault isolation; it's an edit adjacent to the product path, violating the plan's own governing principle, and R0's 1–2 days is priced as if it were additive.

Specific failure modes the plan doesn't define:
- **Reverse connects first** (dashboard radio flipped before forward session exists, or after forward died): is a lone reverse session legal? Which heartbeat owns the socket?
- **Forward drops**: does reverse survive? Shared accept loop — does a stalled forward session block accepting reverse?
- **Two tablets**: role byte distinguishes direction, not identity. Can tablet B stream its camera while tablet A draws? Undefined, and on Wi-Fi the airtime math assumes exactly one tablet.
- The firewall claim itself **holds**: same listening ports, adb reverse multiplexes multiple TCP connections over one tunnel fine. Fault isolation at *byte/writer* level also holds (separate sockets, separate queues). Isolation at *lifecycle* level is what's missing.

Either scope the ConnectionManager change explicitly (new file, own accept path, ports untouched) and price it honestly (~3–5 days for R0, not 1–2), or take codex's cleaner 8082/8083 design — "zero new firewall surface" isn't worth entangling session lifecycles.

### 5. MEDIUM-HIGH — unauthenticated camera on the LAN

The Wi-Fi listener binds 0.0.0.0:8081 and, per HANDOVER, auth has never existed. Forward direction leaked your screen; acceptable personal-tool risk. Reverse streams the **tablet's camera** to whoever connects. The plan adds a privacy-sensitive feed without adding a token/pairing step in HELLO. Cheap fix, must be in R0, not "later."

### 6. MEDIUM — missing lifecycle behaviors (Q5)

- **Rotation:** `REV_START{w,h}` fixes geometry; rotating the tablet mid-stream is undefined. Need either `REV_SET_FORMAT` renegotiation or defined restart-on-rotation. MediaProjection virtual displays letterbox or stall on rotation — test on hardware, don't assume.
- **Consent friction:** on API 31 the system MediaProjection dialog fires **every** Screen-mode start (per findings-x, confirmed). The dashboard radio implies an instant Off→Screen switch; it's actually Off→dialog-tap→start. UX doc should say so.
- **Permission revocation mid-session:** `MediaProjection.Callback.onStop()` must map to a clean REV_STOP + UI reset, not a dead socket.
- **HarmonyOS killing the foreground service:** plan lists thermal only. Huawei's battery/background manager terminating the FGS (or blocking camera-type FGS started while backgrounded) is the more probable failure and needs a test + reconnect path.
- **Feedback loop:** dragging the reverse window onto the captured/virtual display closes the infinity loop (tablet shows the window showing the tablet…). Findings-x prescribed the guard (window pinned to primary, or `FLAG_SECURE` on the SurfaceView, vendor-tested). Absent from the plan.
- **SPS/PPS plumbing:** MediaCodec config-format frames must be forwarded before the first IDR and after any bitrate change, or the MF decoder black-screens until GOP expiry. Unmentioned; classic first bug of this exact pipeline.
- **Decoder drain thread:** HANDOVER's hardest-won lesson (17.9ms stuck frames → 7.4ms with dedicated drain) applies verbatim to the PC-side decoder. Plan says "MF decoder MFT" and stops. Put it in R1's design, not in the debugger.
- **Gate numbers:** "no measurable effect on concurrent drawing" and "zero regression" are not numbers. HANDOVER hands you baselines — pen 240/s worst-gap 16ms, encode median 2–3ms, capture 60/s. Write the thresholds down (e.g., pen worst-gap ≤20ms, encoder p90 +≤1ms) or the gate will be argued, not measured. Same for glass-to-glass: define the measurement procedure (timestamp overlay vs. high-speed comparison) before claiming ≤150ms.
- **x86 build:** Zoom, Teams, Chrome, OBS are all x64 today. Building and registering the Win32 filter doubles R3's surface for near-zero value. Cut it until a named 32-bit consumer exists.

### 7. MEDIUM — softcam vs UnityCapture is no longer a coin flip (Q3)

Verified today: **tshino/softcam** is alive (255 commits, CI badges, CodeQL), MIT including its bundled DirectShow Base Classes, ships x64 **and** Win32 DLLs plus an installer/uninstaller example, and exposes a dead-simple Sender API (`scCreateCamera/scSendFrame`, RGB24 in — one trivial BGRA→RGB24 pass at 720p30 on the PC side). Its one weakness: the README's pitch "many camera applications use DirectShow" is a dated claim, not evidence.

**UnityCapture:** the canonical repository did not resolve today (`schukkowski/UnityCapture` → 404, and GitHub name-search returns no repo actually named "UnityCapture" — only derivatives like huahuahuage/Virtual-Camera-For-Windows, MIT, built *on top of* it). Either the project I remember was renamed/deleted or the plan is pointing at a different URL — either way, **verify the exact repo before calling it a coin flip**. On current evidence: softcam wins on maintenance, installer reference code, API simplicity, and provenance. Not close.

Third option the plan should keep visible (codex ranked it #2): skip the filter, use OBS as host — dominated only if the day-zero test proves the DShow route works everywhere, which is exactly why that test runs first.

### 8. Estimate honesty (Q6b)

12–18 days is optimistic-but-defensible *for the plan as written*, and the plan as written is missing things:

- R0 1–2 days → realistically 3–5 once the ConnectionManager concurrency work (#4), auth token (#5), and dual-end protocol validator updates are priced.
- R3's 4–6 days is fair **only if** the day-zero test passed; if Teams needs workarounds, add days.
- Missing items (#6) add ~2–3 unfunded days.
- The plan excludes the 0.5–1 day bake-off that determines whether phases exist at all.

Realistic envelope once corrected: **15–22 days, with a go/no-go gate on day 1 that can cancel ~8 of them.** And the deeper estimate question is #3: if scrcpy+OBS is acceptable, the honest number for the *worthwhile subset* (camera-as-device only) is closer to 8–10.

### 9. Audio out-of-scope — agreed, with one note

Correct call and correct reason (a virtual microphone endpoint means a signed audio driver/APO — a different certificate universe than an unsigned COM DLL). Document the interim workaround explicitly: SuperClone can play tablet audio locally on the PC without being a system device; nobody needs to wait for signing for that.

---

## What survives scrutiny

- **Handling of the Win10 correction:** MFVC demoted cleanly rather than smuggled back in; deferred-alternative framing ("the ring stays constant between DShow and MFVC") is genuinely good design — keep it.
- **Same-port second connection, firewall claim:** holds (no new listening sockets; adb reverse multiplexes). Only the lifecycle-isolation claim fails (#4).
- **Compatibility matrix with documented negatives** (Windows Camera page won't show it) and the GP-wipes-registration self-heal: both right, and the latter shows the firewall-rule scar tissue was actually read.
- **One-change-per-commit + pen-path freeze:** matches HANDOVER §7's expensive lessons.
- **720p30@6Mbit defaults and thermal worry:** consistent with the measured bandwidth budget (42M forward; Wi-Fi airtime is shared half-duplex — the plan's "Wi-Fi first for reverse, auto-reduce forward" is the right instinct, though it slightly contradicts R1's "no measurable effect on concurrent drawing" over Wi-Fi; USB-tunnel adb contention remains documented-only, which is honest).

## Recommended reorder, concretely

1. **R−1 (day 1, ~half day):** OBS-virtualcam enumeration/delivery test in Zoom/Teams/Chrome/OBS (webcam present *and* absent) + scrcpy camera/screen bake-off on the MatePad. Written go/no-go.
2. **R0:** protocol + auth token + explicitly-scoped second-session design; define reverse-first/two-tablet semantics here. 3–5 days.
3. **Camera-first, not screen-first:** codex's argument stands — screen is commoditized by scrcpy, camera is the unique value. Transport+decode+window spike feeding the camera source; ScreenSource becomes a cheap variant behind the already-planned interface.
4. **Filter last but informed:** softcam (verified alive) unless R−1 found otherwise; drop x86; matrix gate rewritten per R−1 results.