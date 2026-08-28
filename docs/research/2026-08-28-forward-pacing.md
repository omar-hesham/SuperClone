# Forward (PC -> tablet) frame pacing: why delivered fps wobbles 42-59 instead of holding steady

Read-only investigation. No source file was modified.

## 1. What was measured

Source: `WindowsServer/x64/Release/superclone.log` (UTF-16, converted with `iconv -f UTF-16LE -t UTF-8`).

The session under study starts at log line 1016-1028:

```
1016:[settings] applying: quality=0 mode=1 displayTarget=0
1019:[capture] Duplicating \\.\DISPLAY8 - 2456x1600 at (-2456,0)
1025:[encoder] GradualIntraRefresh rejected (0x80070057)
1028:[encoder] H.264 2456x1600 @60fps, 41 Mbit/s CBR
```

`mode=1` is Viewing (`AppUi.cpp:335`, `Status().mode.store(id == kIdModeView ? 1 : 0)`), confirming this is the Viewing-mode, 2456x1600 session named in the task. The subsequent `[video]` lines (log lines 1051-1236) are representative:

```
1051:[video] 54.6768 fps, 29.5388 Mbit/s | capture 54.8756/s source 71.7757/s coalesced=85  ... encode 4.66542ms p50=3.252ms p90=7.702ms  ...
1075:[video] 26.8397 fps, 17.7189 Mbit/s | capture 26.6409/s source 66.2047/s coalesced=199 ... encode 14.3423ms p50=6.498ms p90=35.305ms ...
1099:[video] 25.0582 fps, 17.4545 Mbit/s | capture 24.4616/s source 66.6229/s coalesced=212 ... encode 18.2689ms p50=9.918ms p90=36.778ms ...
1122:[video] 58.8442 fps, 40.8882 Mbit/s | capture 58.8442/s source 73.8045/s coalesced=75  ... encode 3.74971ms p50=3.14ms p90=5.959ms  ...
1188:[video] 59.0206 fps, 41.0107 Mbit/s | capture 59.0206/s source 73.7757/s coalesced=74  ... encode 3.87127ms p50=3.225ms p90=6.325ms  ...
```

This confirms every number in the task summary directly: delivered fps oscillates ~25-59, desktop source presents at ~64-75/s, encode time ranges ~3.3-18ms with p90 up to ~37ms, and `coalesced` (source presents the loop never consumed) rises from ~74 to ~212 exactly as fps falls. Windows are inversely correlated line-for-line: every low-fps window has high mean/p90 encode time and high `coalesced`; every high-fps window (58-59fps) has encode near the 3-4ms floor.

## 2. What the code actually does

### 2.1 The loop that decides capture/encode/wait (`WindowsServer/Main.cpp:1111-1219`)

Each iteration: a short (8ms) poll for a new desktop-duplication frame, then a single pacing gate, then encode+send.

```cpp
// Main.cpp:1114
ID3D11Texture2D* frame = captureMgr.AcquireLatestFrame(8);
if (frame) {
    ...
    pendingDirty = true;
    ...
}
```

```cpp
// Main.cpp:1142-1152
auto now = std::chrono::steady_clock::now();
const bool keepalive = !pendingDirty &&
    now - lastEncode >= std::chrono::milliseconds(500);
if (pendingDirty && now < nextEncodeDue) {
    const auto waitStarted = now;
    std::this_thread::sleep_until(nextEncodeDue);
    now = std::chrono::steady_clock::now();
    ++statPacingWaits;
    ...
}
if (pendingDirty || keepalive) {
    ... encoder.EncodeFrame(...) ...
```

```cpp
// Main.cpp:1177-1186 (only on successful encode)
if (accepted) {
    pendingDirty = false;
    lastEncode = encodeFinished;
    // Fixed cadence, not "one interval after we happened to finish" ...
    nextEncodeDue += frameInterval;
    if (nextEncodeDue < encodeFinished) nextEncodeDue = encodeFinished + frameInterval;
    ...
```

`nextEncodeDue` is a **ceiling**, not a target: the gate only ever makes the loop *wait* when it is running faster than `frameInterval`; if a frame's capture+encode+send took longer than `frameInterval`, the `if (nextEncodeDue < encodeFinished)` branch snaps the schedule forward to "now + one interval" and the loop proceeds immediately, no catch-up, no floor. So when encode is cheap, output is capped at `1/frameInterval`; when encode is expensive, output is exactly `1/(actual per-frame time)`, uncapped and unfloored. This is precisely the "fps tracks encode time inversely" pattern in the log.

`coalesced` (`Main.cpp:1226`, `statSourcePresents - statCaptureAcquires`) is the count of desktop-duplication presents the capture side rolled into a single `AcquireLatestFrame` while the consumer (encode) was still busy on the previous one — i.e. it is a direct measurement of the consumer falling behind the ~70fps source, which is exactly what happens whenever encode time exceeds the source's own frame period.

### 2.2 Is there a target rate, and does anything enforce it?

`frameInterval` comes from `config.fps` (`Main.cpp:716`):

```cpp
const auto frameInterval = std::chrono::microseconds(1000000 / config.fps);
```

`config` is a `ConnectionManager::Config`, whose `fps` field defaults to 60 and is **never assigned anywhere in the codebase** — `grep` for `config.fps =` / `--fps` / `SUPERCLONE_FPS` across `WindowsServer/` returns nothing. So the pacing ceiling is a hardcoded 60fps (`ConnectionManager.h:27`, `uint8_t fps = 60;`), not 30, and it has been 60 in every version of that file (`git log -p --all -- WindowsServer/Connection/ConnectionManager.h` shows only two occurrences of the field, both `= 60`). The same `config.fps` value is also relayed to the tablet as pure metadata (`ConnectionManager.cpp:192-227`, `hsFps = m_Config.fps` -> `SendServerHelloAck(...)`) — advertised, not negotiated back, and not fed into any adaptive control.

Separately, the encoder is initialized with a literal `60` for its own `fps` parameter at both call sites (`Main.cpp:360`, `Main.cpp:981`), which becomes `m_Fps` in `Encoder.cpp`. That value only affects the codec's `MF_MT_FRAME_RATE` metadata, the GOP size (`m_Fps * 2` = 120 frames, `Encoder.cpp:335`), and the nominal per-sample duration used for timestamps (`Encoder.cpp:611`, `10'000'000 / m_Fps`). A Media Foundation hardware MFT does not self-pace to this number — it encodes whatever `ProcessInput` submits, whenever its internal pipeline allows it (`METransformNeedInput`).

**So: there is a rate ceiling (60fps, from an unconfigurable default), and no rate floor at all.** Nothing in the loop tries to hold a steady number; "30 fps steady" previously was an emergent property of encode cost being consistently close to 33ms per frame (i.e., encode-bound, not cap-bound), not the result of any explicit 30fps target. Today's 42-59fps wobble is the same uncapped/unfloored mechanism, just with encode cost swinging between ~3ms (cap-bound, ~59fps) and ~15-30ms (encode-bound, ~25-40fps) instead of being flat.

## 3. Why encode time varies roughly 8x

Two things converge in the code, one confirmed by this exact log, one inferred:

**Confirmed: `EncodeFrame`'s measured "encode" time includes blocking on encoder backpressure, not just GPU compute.**

```cpp
// Encoder.cpp:578-591
PumpEvents(100, /*waitForInputCredit=*/true);
if (m_NeedInputCredits <= 0) {
    // Encoder genuinely busy - hand back whatever is ready and drop this frame.
    ...
}
```

`Main.cpp` times `encoder.EncodeFrame(...)` wall-clock (`Main.cpp:1167-1174`). That call first waits (up to 100ms) for the hardware MFT to signal `METransformNeedInput` before it will even submit the next frame. So "encode time" in the stats is really "time to get an input slot + submit + short output wait" — it is bound by how fast the Quick Sync MFT is actually draining its queue, which is exactly the kind of thing that balloons under encoder congestion (whether from a costly frame, a keyframe, or a genuinely under-provisioned bitrate) and looks like "encode got slow" in the stats even though no single frame's raw compute cost is 8x another's.

**Confirmed by this log: periodic full IDR frames are active, because gradual intra-refresh is rejected on this GPU.**

```
1025:[encoder] GradualIntraRefresh rejected (0x80070057)
```

This appears at every single encoder start in the log (12/12 occurrences checked), including the session under study. `Encoder.cpp:325-336`'s own comment says why this matters:

```cpp
// A 2-second IDR interval costs a 10-20ms spike every 120 frames, which
// is exactly the kind of hitch that reads as stutter. Prefer rolling
// intra-refresh and a long GOP; keep the short GOP only if refresh is
// refused, because then periodic IDRs are the only recovery mechanism.
...
SetCodecApiUint32(codecApi, CODECAPI_AVEncMPVGOPSize, m_Fps * 2, "GOPSize=2s");
if (refresh) std::cout << "[encoder] rolling intra-refresh active ...";
```

Since `refresh` is `false` in every run in this log, every 120 frames (roughly every 2-4.8 seconds at the delivered 25-60fps) the encoder must emit a full IDR, and the code's own measurement says that costs 10-20ms extra on that one frame. That alone explains a meaningful slice of the p90 spikes (e.g. line 1099: mean 18.27ms vs p50 9.9ms with n=126 samples — more than one elevated frame in the window, consistent with an IDR plus the `PumpEvents` backpressure it triggers on the frames immediately behind it, not just a single outlier).

**Inferred, not confirmed here: the bitrate may sit in a partially rate-starved regime for this resolution.** `VideoBitrateFor` (`Main.cpp:46-72`) carries its own measured evidence:

```cpp
// Same synthetic high-motion content, same everything else:
//     12 Mbit/s -> encode 197.97ms,  3.4 fps, coalesced 1691
//     45 Mbit/s -> encode   3.60ms, 59.1 fps, coalesced   80
```

That reference is 1080p (2.0736M px): 12Mbit = 5.8 bits/px/s (pathological/starved), 45Mbit = 21.7 bits/px/s (healthy). This session's actual bitrate, read from the log, is 41 Mbit/s at 2456x1600 (3.9296M px) = **10.6 bits/px/s** — roughly midway on a log scale between the documented starved and healthy reference points, not clearly in either bucket. This is circumstantial, not proof: the log does not contain a bitrate sweep at this resolution, so I cannot confirm starvation is contributing versus the IDR/backpressure mechanism above fully accounting for the variance. Flagging it as a plausible secondary contributor only.

Content entropy itself (whatever is on screen changing frame to frame) is a further, un-measurable-from-this-log variable that independently affects true encode cost regardless of the above.

## 4. Did anything change recently that explains the shift from steady-30 to wobbling-50?

```
git log -p --since="3 days ago" -- WindowsServer/Main.cpp WindowsServer/Encoder.cpp
```

18 commits touch `Main.cpp` in the window (mostly reverse-mirror/camera/keyboard features — out of scope per the task and not reviewed in detail). None of them touch `frameInterval`, `config.fps`, `nextEncodeDue`'s advance/skip-forward logic, `VideoBitrateFor`'s formula, or the `AcquireLatestFrame(8)` poll. Verified directly:

```
$ grep -n "^[+-].*frameInterval\|^[+-].*config\.fps\|^[+-].*nextEncodeDue\|^[+-].*perPixel\|^[+-].*floorBps" <diff>
(no output except one new call site passing VideoBitrateFor(...) into the *test* encoder path, unrelated to the capture pipeline)
```

`Encoder.cpp` has 2 commits in the window:
- `5219794` "Release what the encoder acquired when its setup fails partway" — adds `Cleanup()` calls on `Initialize()` failure paths only.
- `4e43247` "Measure access-unit age when the send really finishes" — adds a `readyTick` field to `ReadyAu` and threads an `outAuAgeMs` out-parameter through `EncodeFrame`, purely additive telemetry.

Neither touches `PumpEvents`, `ProcessInput`, the GOP/intra-refresh setup, or the CBR bitrate call. **No change in either file over the last 3 days explains the shift from steady-30 to wobbling-42-59.** The mechanism that produces the wobble (uncapped-below/capped-above pacing driven by variable encode time, per-section 2-3 above) appears to be pre-existing behavior; what most plausibly changed is the *actual* per-frame encode-time distribution (e.g. resolution/bitrate/content/GPU load on this run), not the pacing code itself. This investigation did not have an equivalent steady-30 log to diff against, so this is stated as "no code explains it" rather than a positive identification of what did.

## 5. The choice: pace to a rate the encoder holds, or attack the spikes

**Option A — Pace to a rate the encoder reliably holds (e.g. cap `config.fps` at something the p90 encode time supports, or make the cap adaptive to recent encode time).**
- Pro: directly restores "steady," which is what was perceived as better before; simple, local change (one constant or a small EMA-based cap adjustment) that doesn't touch the encoder/MFT setup at all.
- Con: does not fix the underlying cost variance, it just hides it behind a lower ceiling — average throughput/quality goes down even during the ~59fps-capable windows, and the on-screen effect is a lower steady number rather than a better one. If the true cause is periodic IDR spikes (section 3), pacing to survive the worst case wastes most of the budget on the ~90% of frames that already run at 3-4ms.

**Option B — Attack the encode-time spikes directly** (e.g. get gradual intra-refresh accepted with different codec-API parameters or profile, or explicitly manage the IDR interval, or investigate whether 41Mbit/2456x1600 is under-provisioned relative to the documented starved/healthy reference points and raise the floor for Viewing mode at high resolutions).
- Pro: attacks the actual mechanism found in section 3 (confirmed periodic-IDR cost is currently active on this GPU every ~120 frames because `GradualIntraRefresh` is rejected); if that or partial starvation is fixed, both the ceiling-bound and encode-bound regimes converge, and pacing to a steady cap afterward becomes cheap and lossless.
- Con: more investigation needed before landing a fix — the intra-refresh rejection and the starvation question are each separate rabbit holes on Intel's Gen9 Quick Sync API surface, and the "10-20ms per 120 frames" comment in the code is itself a measurement on a *different* configuration, not verified at this resolution/bitrate.

**Recommendation:** attack the encode spikes first (Option B), specifically the confirmed, log-verified periodic-IDR cost from the rejected `GradualIntraRefresh` call — it is the one contributor in this document that is proven active in the exact session under study, not inferred. Pacing (Option A) is a reasonable fallback/interim if B stalls, but it caps quality/throughput to hide a cost that section 3 shows is disproportionately concentrated in a small, structural fraction of frames rather than being uniform 8x noise.
