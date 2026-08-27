r own app. FALLBACK.** [C on existence, I on Huawei reliability]
- `dispatchGesture` (Path-based) for taps/swipes; `InputConnection.setText`/IME for text. No adb, works over pure Wi-Fi. **Wired into our app uid — this is the one path we can host natively.**
- **Latency/reliability for continuous drag (the hard case):** a `GestureDescription` is dispatched **asynchronously**; the system takes ~50–150 ms to execute and there is a hard cap on in-flight gestures — you cannot stream a moving target. A *single* drag is smooth if you encode the whole stroke as one `Path` up front, but **tracking a moving slider/canvas in real time is janky** (you'd re-issue gestures at the rate limit, not follow continuously). **Huawei battery management (`PowerGenie`/app-launch control) kills the service** within minutes unless the app is locked in "Manage manually / Don't allow auto-launch" — a manual, fragile step.
- Good for: clicking, typing, one-shot swipes. Poor for: pen-like continuous drag.

**③ Dead on non-root (state plainly):** Device Owner / DPC `DevicePolicyManager` injection APIs require provisioning (not possible on a consumer MatePad without a factory reset + QR provisioning). Huawei PC-mode (EasyProject/Multi-Screen Collaboration) protocols are closed and require Huawei PC silicon. `/dev/uinput` needs root. MediaTek uinput N/A (this is Kirin). **All out.**

**Recommendation:** **Primary = ① (shell-uid injection over our adb tunnel). Fallback = ② (AccessibilityService) for Wi-Fi-without-adb.**
- **Drag latency, ①:** injection into `InputManager` is sub-ms at the OS; end-to-end = our USB transport (<1 ms) + app processing ≈ **<16 ms per move sample**; continuous drags feel native (scrcpy-class). Over adb-Wi-Fi: +1–3 ms.
- **Drag latency, ②:** ~**50–150 ms per gesture** dispatch, rate-limited; continuous tracking effectively unusable, one-shot drags acceptable.

---

## Q2 — Three selectable modes (both PC dashboard + tablet UI)

Mode switch must ride `MSG_REV_CONTROL` (PC→tablet) **and** a new tablet→PC equivalent; neither inbound handler exists yet on the tablet (see Q1). Reuse the `MSG_SELECT_DISPLAY` pattern but extend the payload to a mode byte + sub-param (e.g. camera facing).

**Mode 2 — "monitor for the tablet" high-quality fullscreen:**
- **Resolution:** today `chooseEncoder` caps at **1280×800** (size list `ReverseCapture.kt:292`). Native 2456×1600 is absent — add it and test `areSizeAndRateSupported`. At native the encoder cost and bitrate budget balloon; likely need ~25–40 Mbit/s.
- **Decode budget — the code's assumption is questionable [I]:** `ReverseVideoReceiver.cpp:44` deliberately picks the **software** MF H.264 decoder "because hardware decode shares Quick Sync with the forward encoder." On Intel Gen9 (Skylake HD 530) **decode (VDBOX) and encode (VEBOX) are separate fixed-function blocks** — concurrent decode+encode does *not* contend. The comment is a hypothesis, not a measurement. Software decode of 2456×1600@60 (~3.7 Mpix/frame, 2.4× 1080p) will likely **saturate CPU** and drop frames; **hardware QSV decode is the correct choice and is safe**. Action: try `MFT_ENUM_FLAG_HARDWARE` decode for Mode 2 and **measure** forward-encode p90; only fall back to software at a *reduced* reverse resolution (e.g. 1600×1000) if p90 regresses. Don't pre-commit to software.
- Window: borderless fullscreen on the chosen monitor; the renderer already has a `forbiddenMonitor`/feedback guard (`ReverseVideoSink.cpp:90`).
- **Value/effort:** high value, medium effort (resolution list + decode-mode selection + window state).

**Mode 3 — tablet as Windows camera (front/back):**
- The softcam plan (findings-plan-review-*) correctly settled **softcam** (MIT, x64 **and** x86 DLLs) over UnityCapture, and `MFCreateVirtualCamera` is correctly ruled out on 19045. **But verify enumeration first** (findings-plan-review-antigravity/codex agree: gate the DirectShow matrix *before* building the pipeline — New Teams/Chrome are MF-first and may ignore a plain `regsvr32` filter).
- **Smallest correct path from NV12 → softcam:** `ReverseVideoReceiver` already produces NV12 either in a D3D11 texture or a CPU buffer (`UploadCpuNv12`, `ReverseVideoReceiver.cpp:352`). Copy that NV12 into **softcam's shared-memory ring** at a **fixed** resolution (e.g. 1280×720 or 1920×1080; pick one and letterbox the encoder output to it). No D3D→DS transform needed — softcam consumes NV12/RGB from shmem. This is a *separate* producer thread reading the same decoded texture the window uses; the window path is untouched.
- **Zero-renegotiation front/back switch [C logic]:** keep the **encoder alive**; only swap the **input Surface producer**. Camera2 `createCaptureSession(listOf(encoderInputSurface), …)` onto the *new* camera retargets the same `MediaCodec` input Surface — SPS/PPS unchanged, decoder keeps its cached CSD, no encoder renegotiation. Force one IDR on switch (`requestSyncFrame`, already exists) so the PC decoder re-syncs cleanly. You **cannot** open both cameras to one surface, but you don't need to — close A, open B, retarget surface. **Resolution stays fixed → the softcam ring and DS pin never renegotiate.** This is the correct minimal design; "Camera2 dual open + cached CSD" is overkill and risks two producers racing one Surface.
- **Value/effort:** high value, high effort (softcam build + shmem producer + camera source + the enumeration gate). Do the enumeration gate Day 0.

**Switching surface (both modes):** add `MSG_REV_CONTROL` subcommands PC→tablet (mode set) and mirror them as tablet-UI buttons; tablet→PC uses a new control frame. Currently neither direction handles mode commands.

---

## Q3 — The distortion bug

**Diagnosis — chain confirmed [C]:**
1. Transport is **TCP** (`ReverseProtocolSession`), so no in-flight packet loss. The 68 dropped of 3601 are **sender-side** drops: `ReverseProtocolSession.sendVideo` drops the oldest **non-IDR** AU when the 8-deep queue is full (`ReverseProtocolSession.kt:75`). A P-frame is silently discarded → never reaches the PC.
2. The PC `ReverseVideoSink` *does* drop non-IDR on **backlog** (`ReverseVideoSink.cpp:55`), and `WorkerLoop:165` keeps "newest complete AU" **only when backlog builds** (queue>1 and front not config+IDR). That handles congestion, **not a silent mid-GOP gap**.
3. `ReverseVideoReceiver::FeedAccessUnit` feeds AUs **in decode order with no reference-gap detection** (`ReverseVideoReceiver.cpp:169`). A missing P-frame → decoder predicts from a **missing reference** → **smear/garbage until the next IDR** (GOP = `KEY_I_FRAME_INTERVAL = 2`, `ReverseCapture.kt:86`). That 2 s ceiling exactly matches "distortion *after a while*." The "newest complete decodable boundary" claim is true only for backlog, not for reference loss. **Confirmed.**

**Fix set — do ALL FOUR, ranked by value/effort:**
1. **REV_REQUEST_IDR (PC→tablet) — highest value, low effort [C design].** On decoder error/concealment (or a glitch detector in `FeedAccessUnit`), PC sends `MSG_REV_CONTROL` requesting an IDR; tablet bumps `requestedGeneration` → `requestSyncFrame` already fires on generation change (`ReverseCapture.kt:186`). Caps smear from ≤2 s to **<100 ms**.
2. **Receiver drop-until-IDR — high value, low effort [C].** Add a `waitingForIdr` flag in `FeedAccessUnit`/`WorkerLoop`; on detected gap/decoder error, **discard every non-IDR AU** until the next `FLAG_VIDEO_CONFIG` arrives, instead of feeding garbage. This is the missing half of the "decodable boundary."
3. **Shorter GOP — medium value, trivial effort [C].** `KEY_I_FRAME_INTERVAL` 2 → **1** (or 0.5). Caps worst-case smear even before REQUEST_IDR lands.
4. **Bitrate floor for video — medium value, medium effort [I logic].** Dropping is driven by encoder/queue pressure. For video content, raise the target (or drop resolution) so fewer P-frames are sacrificed. Secondary to 1–3.

**The 10.8 Mbit/s vs 6 M target — diagnosed [C code, I on Huawei VBR]:**
- `chooseEncoder` sets `KEY_BIT_RATE = 6_000_000.coerceIn(range)` and `KEY_FRAME_RATE = 30` (`ReverseCapture.kt:85,345`), but the VirtualDisplay presents at **~60 fps** (encoder encodes every frame; `KEY_FRAME_RATE` is only an RC hint). With fps **understated 30 vs 60**, the RC budget per frame is halved → real rate ~doubles.
- Huawei encoders **default to VBR** (`BITRATE_MODE_VBR`); `KEY_BIT_RATE` is a soft average, not a cap, and high-motion YouTube bursts above it → the observed **10.8 Mbit/s**.
- **Fix:** set `KEY_BITRATE_MODE = BITRATE_MODE_CBR` and pass the **real** capture fps to `KEY_FRAME_RATE` (or accept VBR but size the budget for 60 fps). For a latency-bounded mirror, **CBR is preferable** (stable, predictable decode budget). Mark the VBR→CBR recommendation as **inferred-but-high-confidence**; confirm on-device by logging `statBytes` (already printed, `ReverseCapture.kt:233`).

**Ranking:** REV_REQUEST_IDR = drop-until-IDR (tie, do together) > shorter GOP > bitrate floor.

---

## Q4 — Protected video goes BLACK

**Cause — confirmed by design, not a decode/color bug [C].** `MediaProjection` cannot capture `FLAG_SECURE` / `SurfaceView` secure layers; Android **deliberately delivers black** for those regions. Signature matches: only the video rectangle is black, surrounding UI mirrors fine, and it's exactly the apps that use Widevine L1 / secure presentation (streaming, some banking). A decode or NV12→BGRA bug would corrupt *everything*, not a clean rectangular black.

**What is and isn't possible on non-root — plain:**
- **Any legitimate way to capture secure surfaces without root? NO.** By design, and we must **not** try to defeat DRM (legal + impossible without root/exploit). [C]
- **Should the app detect and tell the user honestly? YES.** Generic secure-layer detection from the capture side is unreliable (MediaProjection gives no "this was secure" flag). Practical honest approach: (a) on the **tablet app**, when a known DRM player is foreground, show an in-app notice and/or send a `MSG_REV_CONTROL` "protected-content" status the PC renders as an overlay; (b) on the **PC**, detect "expected motion region is uniformly black" as a heuristic fallback and show *"This content is protected by DRM and cannot be mirrored"* instead of a confusing black rect. Honesty over silence. [I on detection method, C on the obligation]

**Per-mode boundary — the honest line:**
- **Mirrors fine:** the entire tablet display **except** `FLAG_SECURE` regions — all non-DRM apps, the launcher, drawing, and **cameras** (Mode 3 uses Camera2 as a *separate* source, never the secure display surface, so front/back cameras are not affected). [C]
- **Cannot mirror (black by design):** DRM/secure video (Widevine L1 streaming, some secure players), and any app marking its surface secure.
- So Mode 3 (camera) and forward "monitor" mode and reverse mirror of ordinary apps are all clean; **only DRM video is black**. The UI should state exactly this: "Everything mirrors except DRM-protected video, which shows black by design."

**Net:** Q4 needs no protocol change beyond a status `MSG_REV_CONTROL` subcommand + an honest overlay on both the tablet and PC windows. Do **not** chase a "fix" for the black — it is correct behavior.

---

### Cross-cutting prerequisite (blocks Q1 + Q2)
The tablet's `ReverseProtocolSession` has **no inbound control handler** today. PC→tablet commands (input-enable, mode select, REV_REQUEST_IDR, protected-content status) require: (a) handling `MSG_REV_CONTROL` on the tablet side, and (b) defining a command byte set distinct from the current `REV_STOP_*` reason codes. That's the first implementation task whenever you move from research to build.
--- end report ---

result: C:\Users\DELL\AppData\Local\Temp\delegate-relay\Screen_clone-4Uv7Kb\result.json
relay does not commit. Review the diff, re-run the project gates yourself, then commit from the orchestrator.
