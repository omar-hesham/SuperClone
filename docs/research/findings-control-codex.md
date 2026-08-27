# Technical research report: PC control, three-mode UX, reverse-stream recovery, and protected video

## Executive conclusion

1. The best control path is a scrcpy-style shell agent launched by the PC through ADB. The installed SuperClone APK cannot itself obtain system-wide input injection privileges. Use AccessibilityService plus a SuperClone IME as the no-ADB fallback.
2. Treat the three reverse modes as explicit negotiated profiles, not UI-only labels. Native 2456×1600@60 is feasible only if the MatePad encoder advertises the exact size/rate and AVC Level 5.1; it should start around 36–45 Mbit/s over USB.
3. The distortion is caused by decoder dependency loss. The PC currently jumps to the newest complete access unit, but a complete P-frame is not independently decodable. Implement dependency-aware dropping, PC→tablet IDR requests, a one-second GOP, and corrected CBR/fps configuration.
4. Protected-video black regions are Android’s intended secure-surface behavior. No legitimate third-party non-root capture path exists. Show an honest “likely protected content” notice; do not attempt a DRM bypass.

Labels below:

- **Confirmed**: established from current code, tonight’s measurements, the attached MatePad, or platform documentation.
- **Inferred**: strong engineering inference requiring a hardware test.
- **Recommended**: proposed design.

---

## 1. Controlling the tablet from the PC

### Ranked paths

| Rank | Path | Availability | Drag behavior | Verdict |
|---|---|---|---|---|
| 1 | Shell-UID injection, scrcpy model | Requires an ADB transport to start/recover the agent | Raw DOWN/MOVE/UP at 60 Hz or higher | Primary |
| 2 | AccessibilityService + SuperClone IME | No ADB after user enables both services | Serialized, asynchronous gesture segments | Fallback |
| 3 | AOA/UHID physical mouse | USB or shell-dependent; relative pointer semantics | Usable as mouse, poor absolute window mapping | Optional rescue path |
| — | Device Owner/DPC | No general input-injection API | N/A | Dead |
| — | Ordinary app reflection into InputManager | Fails permission check | N/A | Dead |
| — | `/dev/uinput` from the installed app | Blocked by device-node permissions and SELinux | N/A | Dead |
| — | Huawei PC-mode/private protocols | Undocumented, unstable, no supported SDK | Unknown | Do not build on it |

### Primary: a separate shell-UID control agent

**Confirmed:** scrcpy starts a server dex/jar with `app_process`, receives control messages in that process, and invokes the hidden `InputManager.injectInputEvent()` method. It uses asynchronous injection for touch motion. See scrcpy’s [developer documentation](https://github.com/Genymobile/scrcpy/blob/master/doc/develop.md) and [InputManager wrapper](https://github.com/Genymobile/scrcpy/blob/master/server/src/main/java/com/genymobile/scrcpy/wrappers/InputManager.java).

AOSP’s `InputManagerService` explicitly checks `android.permission.INJECT_EVENTS`, and the AOSP shell package explicitly requests that permission. [InputManagerService enforcement](https://android.googlesource.com/platform/frameworks/base/+/4a4b419a094c/services/core/java/com/android/server/input/InputManagerService.java), [shell manifest](https://android.googlesource.com/platform/frameworks/base/+/542349a/packages/Shell/AndroidManifest.xml).

**Device-confirmed tonight:** a read-only check on the connected MatePad reported:

```text
com.android.shell
userId=2000
android.permission.INJECT_EVENTS: granted=true
```

That is encouraging evidence that Huawei preserved the standard shell permission on this device. It does not yet prove that Huawei’s modified input service accepts every injected MotionEvent source/display combination.

#### Can the installed Android app host it?

No.

The regular SuperClone APK runs under its application UID. Reflection changes API visibility, not Binder authorization: `InputManagerService` will still see the app UID and reject system-wide injection. Declaring `INJECT_EVENTS` in the app manifest does not help because this is a platform/signature privilege.

The correct packaging is:

```text
SuperClone PC
  ├─ version/hash-check control-agent.jar
  ├─ adb push to /data/local/tmp/
  ├─ adb shell CLASSPATH=... app_process / com.superclone.control.Main ...
  └─ persistent authenticated control socket
          ↓
     InputManager.injectInputEvent(..., ASYNC)
```

The code can be distributed alongside SuperClone or adapted from scrcpy, but it must execute as a separate shell-UID process. Relaunch it when the PC session starts, after device reboot, after adbd restarts, or after helper failure. It need not restart merely because the reverse-video socket reconnects if its own process/socket remains healthy.

Security requirements:

- Bind the helper to an ADB-forwarded local/abstract socket, not an unauthenticated LAN port.
- Pass a random per-launch nonce.
- Version/hash-check the pushed jar.
- Capture PC window coordinates only inside the rendered video rectangle.
- Map letterboxing, rotation, and physical display ID before creating MotionEvents.
- Coalesce MOVE events to the newest sample; never queue seconds of stale drag input.
- Use clipboard/paste or an IME for Arabic and other Unicode text rather than synthesizing character keycodes.

#### Huawei risk

**Confirmed:** the shell permission exists.

**Unconfirmed:** Huawei may still apply vendor checks based on event source, target display, secure UI, or debugging policy. There is no documented Huawei equivalent of Xiaomi’s “USB debugging (Security settings)” toggle. scrcpy documents that some OEM builds reject injection despite ordinary USB debugging being enabled. [scrcpy prerequisites](https://github.com/Genymobile/scrcpy/).

Therefore the first implementation gate should be a tiny helper that injects DOWN→MOVE→UP inside SuperClone’s own visible test activity and reports the Boolean result or exception. Test:

- Tap.
- Continuous slider drag.
- Scroll.
- Long press.
- Keyboard and Arabic paste.
- Rotation.
- System Settings and two normal third-party apps.
- Reconnect after USB removal.

If Huawei returns `SecurityException` or `false`, do not spend time trying to move the same code into the APK; go directly to Accessibility.

#### Wi‑Fi behavior

The requirement is “an available ADB transport,” not necessarily port 5555.

Android 11+ supports paired Wireless Debugging with dynamic TLS ports. Legacy `adb tcpip 5555` remains an option after an initial USB connection. [Android ADB wireless documentation](https://developer.android.com/tools/adb#wireless).

For this Huawei build:

- If paired Wireless Debugging works, use it to launch/recover the helper.
- Otherwise use USB to run `adb tcpip 5555`, then reconnect over Wi‑Fi.
- If no ADB path exists, use Accessibility.
- A previously launched detached helper may survive loss of ADB, but that is not a reliable reboot/recovery contract.

### Fallback: AccessibilityService plus IME

Accessibility can issue taps and swipes through `dispatchGesture()` when the user explicitly enables a service declaring `canPerformGestures`. API 26 added `continueStroke()`, which can preserve a pointer-down state across consecutive gesture descriptions. However, dispatching another gesture cancels a gesture already in progress, so segments must be serialized through completion callbacks. [Android Accessibility gesture guide](https://developer.android.com/guide/topics/ui/accessibility/service), [`dispatchGesture()` contract](https://developer.android.com/reference/android/accessibilityservice/AccessibilityService), [`continueStroke()`](https://developer.android.com/reference/android/accessibilityservice/GestureDescription.StrokeDescription).

Recommended drag implementation:

- On mouse-down, start a short stroke with `willContinue=true`.
- Aggregate PC motion into 33–66 ms path segments.
- Submit the next `continueStroke()` only when the previous segment completes.
- Coalesce stale motion to the newest point.
- On mouse-up, submit the final continuation with `willContinue=false`.
- If a segment is cancelled, synthesize a clean restart only after reporting the broken drag state.

Text handling:

- Use `ACTION_SET_TEXT` when the focused accessibility node advertises it. [Android `ACTION_SET_TEXT`](https://developer.android.com/reference/android/view/accessibility/AccessibilityNodeInfo.AccessibilityAction).
- Supply an optional SuperClone IME for arbitrary focused editors; `InputConnection.commitText()` is the supported text path. [Android IME guidance](https://developer.android.com/reference/android/inputmethodservice/InputMethodService).
- Custom canvases, games, terminals, and inaccessible WebViews may support neither path consistently.

Huawei is a concrete reliability risk: Huawei’s own support documentation says third-party Accessibility services may turn off after background cleanup or reboot and recommends manual app-launch management/background permission. [Huawei Accessibility-service behavior](https://consumer.huawei.com/cn/support/content/zh-cn00410039/).

### Latency expectations

These are **planning estimates**, not measurements from the current build.

| Path | Injection-only expectation | Closed-loop PC input → updated PC mirror | Sustainable live drag |
|---|---:|---:|---:|
| Shell agent, USB or good LAN | p50 5–15 ms; p95 20–40 ms | p50 45–90 ms; p95 roughly 100–140 ms | 60 Hz; 120 Hz input can be coalesced |
| Accessibility | p50 50–100 ms; p95 150–300 ms | commonly 120–250 ms; worse under load | Approximately 15–30 reliable updates/s |

Accessibility should be acceptable for tapping, scrolling, and ordinary sliders. It is not a credible substitute for scrcpy-like continuous drawing or precision dragging.

### Recommendation

Use the shell agent as the primary path, with AccessibilityService plus IME as the user-enabled fallback. Keep a third state, “View only,” when neither injection path is available.

---

## 2. Three reverse modes

### Recommended profiles

| Mode | Tablet source/profile | PC behavior | Input |
|---|---|---|---|
| View-only mirror | MediaProjection, 1280×800@30, 8–10 Mbit/s CBR | Normal resizable window | Disabled |
| Interactive monitor | MediaProjection, native 2456×1600@60 when supported, 36–45 Mbit/s CBR on USB | Borderless fullscreen on a chosen noncaptured monitor | Shell agent, then Accessibility fallback |
| Windows camera | Camera2, fixed 1280×720@30, approximately 8 Mbit/s CBR | DirectShow “SuperClone Camera”; optional preview | Camera controls only |

The view profile should explicitly enforce 30 fps. Today the code requests 30 but the observed output is ~59.6 fps. Android provides `KEY_MAX_FPS_TO_ENCODER` specifically so surface-input encoders can discard excessive source frames. [`MediaFormat` encoder keys](https://developer.android.com/reference/android/media/MediaFormat).

### Native monitor mode

2456×1600@60 represents approximately 235.8 million pixels/s, 3.84× today’s 1280×800 pixel rate.

For H.264:

```text
ceil(2456 / 16) × ceil(1600 / 16) × 60
= 154 × 100 × 60
= 924,000 macroblocks/s
```

That exceeds AVC Level 5.0 but fits Level 5.1’s 983,040 macroblocks/s with little margin. [ITU H.264 level table](https://www.itu.int/dms_pub/itu-r/opb/rep/R-REP-BT.2042-3-2009-PDF-E.pdf).

Therefore native60 must require all of:

- `areSizeAndRateSupported(2456,1600,60)`.
- High/Main profile with Level 5.1 or higher.
- Correct encoder width alignment; do not silently round down without transmitting crop/display geometry.
- No B-frames.
- Actual 60 fps configuration, not 30 requested with 60 delivered.
- A successful 30-minute thermal run.

The current encoder chooser only considers resolutions up to 1280×800 and levels through 4.2, so native mode is not a UI-only change. [ReverseCapture.kt](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:292>).

The observed 10.8 Mbit/s at 1280×800@60 scales to about 41.5 Mbit/s at native resolution for equal bits per pixel. A sensible starting range is:

- USB: 40 Mbit/s target, 36 Mbit/s floor, 50–55 Mbit/s ceiling.
- Wi‑Fi: 24–32 Mbit/s, falling back in reverse resolution/fps before degrading the forward drawing path.
- If native60 fails: try roughly 1920×1200@60, then native30, then 1920×1080@60.

Fullscreen should be a real borderless `WS_POPUP` window on the selected physical monitor, with F11/ESC restoration, per-monitor DPI handling, cursor hiding after idle, and exact letterbox-aware coordinate mapping. Retain the current feedback-loop prohibition against presenting on the captured virtual display.

### PC decoder budget and Quick Sync

**Confirmed:** the current receiver deliberately enumerates the synchronous software H.264 MFT first. Its source comment says hardware decode previously increased the latency-sensitive forward encoder’s p90. [ReverseVideoReceiver.cpp](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseVideoReceiver.cpp:44>).

At native60, software decode must handle approximately the workload of 4K30. The CPU-output path also uploads about:

```text
2456 × 1600 × 1.5 × 60 ≈ 354 MB/s
```

of NV12 data before video processing.

Hardware decode is architecturally attractive because it can return DXGI NV12 surfaces without that CPU upload. Intel describes Quick Sync as dedicated hardware media processing, but that does not guarantee isolation between simultaneous decode, encode, GPU conversion, memory traffic, clocks, power, and driver scheduling. [Intel Quick Sync overview](https://www.intel.com/content/www/us/en/support/articles/000037112/graphics.html).

Answer to “is hardware decode safe?”: **not yet proven safe on this machine**. Separate functional blocks do not constitute a resource-isolation guarantee, and the current code records the opposite operational conclusion.

Recommended A/B gate:

- Software MF decoder, native60.
- Hardware MF decoder with DXGI surfaces, native60.
- Simultaneous forward native stream and real pen drawing.
- 30 minutes each.
- Require forward encoder p90 ≤4 ms, 240 input samples/s with no loss, reverse presentation ≥59 fps, no growing queue, stable thermal behavior, and no user-visible pen regression.

If hardware passes, use it for Monitor mode. Otherwise retain software decode and reduce the reverse profile.

### Windows camera path

`MFCreateVirtualCamera` cannot be used on Windows 10 build 19045; its minimum supported client is build 22000. [Microsoft API requirements](https://learn.microsoft.com/en-us/windows/win32/api/mfvirtualcamera/nf-mfvirtualcamera-mfcreatevirtualcamera). The previously selected DirectShow/softcam direction remains correct for this OS.

The smallest low-risk path is:

```text
ReverseVideoReceiver H.264 decode
        ↓
D3D11 NV12 texture
        ├─ existing preview renderer
        └─ D3D11 VideoProcessor:
             scale + rotate + letterbox to fixed 1280×720
                  ↓
             BGRA staging readback
                  ↓
             pack RGB24 into versioned shared-memory ring
                  ↓
             vendored softcam-style DirectShow filter
                  ↓
             Zoom / Teams / Chrome / OBS
```

Upstream softcam already exposes a sender API and handles cross-process delivery, but its simple API accepts three-byte pixels. [softcam project](https://github.com/tshino/softcam). Keeping the filter dumb and doing conversion in SuperClone is the smallest compatibility-first implementation.

A later optimization can advertise NV12 and halve shared-memory bandwidth, but only after the application compatibility matrix proves those consumers accept NV12 from this DirectShow filter.

Shared-memory requirements:

- Fixed 1280×720@30 media type for the filter’s lifetime.
- Three slots, fixed-width versioned header.
- Width, height, stride, pixel format, generation, sequence and producer state.
- Producer fully writes a slot before atomically publishing its index.
- Each consumer independently copies the newest slot; no shared read pointer.
- Current-user-only mapping ACL.
- Filter keeps clocking a “Tablet disconnected” or last-frame slate if the producer vanishes.

At 720p30, RGB24 movement is about 83 MB/s, acceptable enough to validate before optimizing.

### Front/back switching without DirectShow renegotiation

Do not depend on dual camera open. Android only permits concurrent front/back sessions when the exact combination is advertised by `getConcurrentCameraIds()` and passes the session-configuration check. [Camera2 concurrency](https://developer.android.com/reference/android/hardware/camera2/CameraManager), [AOSP concurrent-camera design](https://source.android.com/docs/core/camera/concurrent-streaming). It also increases ISP and thermal load.

Recommended design:

```text
Camera2 front or back
       ↓
SurfaceTexture / external OES texture
       ↓
OpenGL transform: rotation + crop + front-camera mirror
       ↓
persistent MediaCodec input Surface, fixed 1280×720@30
```

On camera switch:

1. Stop repeating and close the current capture session/device.
2. Open the other camera.
3. Attach it to the SurfaceTexture/GL producer.
4. Keep the MediaCodec instance and its input Surface alive.
5. Render the first transformed frame.
6. Request an IDR immediately.
7. Freeze the last frame or show “Switching camera…” during the expected roughly 0.3–1.0 second gap.

A `SurfaceTexture` is specifically supported as a Camera2 output and GL input. [Android SurfaceTexture](https://developer.android.com/reference/android/graphics/SurfaceTexture).

Keeping the encoder alive preserves resolution, profile and CSD, so neither the MF decoder nor DirectShow negotiates a new format. If Huawei forces encoder recreation, use a new stream generation plus cached CSD and IDR; the PC camera producer must still scale it into the unchanged 1280×720 DirectShow format.

Camera mode also requires `CAMERA`, `FOREGROUND_SERVICE_CAMERA`, and a service type containing `camera|mediaProjection`. The current manifest declares only MediaProjection foreground-service support. [AndroidManifest.xml](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/AndroidManifest.xml:7>).

### Bidirectional mode-control protocol

The existing `MSG_REV_CONTROL` cannot simply be reused with arbitrary new payloads:

- It currently means tablet→PC stop/error.
- Its payload is `reason byte + text`.
- The tablet reverse reader rejects unexpected inbound message types. [ReverseProtocolSession.kt](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/protocol/ReverseProtocolSession.kt:120>).
- `StatusBoard.mode` already means forward Drawing/Viewing and must not be overloaded. [StatusBoard.h](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/StatusBoard.h:33>).

Recommended control envelope:

```text
version
opcode
requestId
stateRevision
payload
```

Opcodes:

```text
SET_MODE       VIEW | MONITOR | CAMERA
MODE_STATE     APPLYING | WAIT_PERMISSION | ACTIVE | FAILED
SET_CAMERA     FRONT | BACK
REQUEST_IDR    reason + lastGoodSequence
STOP           reason + detail
```

Make `MSG_REV_CONTROL` bidirectional only behind a negotiated capability or protocol-version bump. Do not silently reinterpret today’s stop payload.

Use one state reducer:

- Either UI submits `SET_MODE`.
- The PC SessionRegistry assigns a monotonic revision and sends the authoritative desired state.
- The tablet applies it and returns `MODE_STATE`.
- Screen modes may return `WAIT_PERMISSION` until the user approves MediaProjection locally.
- Camera mode may wait for local camera permission.
- If disconnected, the tablet may change locally, persist the preference, and reconcile on reconnect.

This gives both UIs the same state rather than two dropdowns that merely look synchronized.

---

## 3. Distortion after YouTube playback

### Confirmed causal chain

The 120-second gate did **not** lose packets in the tablet or TCP path:

```text
sent=3601 received=3601 decoded=3533 presented=3533
```

[codex-steps56-report.md](</C:/New folder (3)/hostinger/Screen clone/docs/research/codex-steps56-report.md:50>).

Therefore those 68 gate frames were discarded after the PC accepted them.

The PC sink currently does this when backlogged:

1. If the front AU is not config+IDR, select `m_Queue.back()`.
2. Clear every intermediate AU.
3. Feed that newest AU directly to the decoder.

[ReverseVideoSink.cpp](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/ReverseVideoSink.cpp:163>).

That preserves a syntactically complete access unit, not a decodable prediction chain. If the selected AU is a P-frame referring to any discarded frame, the decoder performs concealment or predicts from stale references. The result is smearing, displaced blocks, or persistent corruption until the next IDR.

The Android eight-AU queue has the same dependency problem when it removes a non-IDR under pressure. [ReverseProtocolSession.kt](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/protocol/ReverseProtocolSession.kt:66>).

A second defect complicates recovery: periodic keyframes are only marked `FLAG_VIDEO_CONFIG` while `bootstrapPending` is true. Once initial bootstrap completes, later keyframes are sent without an explicit keyframe flag. [ReverseCapture.kt](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:217>).

### Correct fix set

Use all four proposed measures, but understand their roles.

#### 1. Decoder-aware dropping — mandatory

Best case: decode every compressed AU so the reference chain remains intact, but publish only the newest decoded output frame to the renderer.

If the compressed decoder input itself must be dropped:

- Detect a sequence discontinuity or local queue purge.
- Flush the MFT.
- Enter `WAIT_FOR_IDR`.
- Discard every non-keyframe AU.
- Resume only on a config+IDR boundary.

“Jump to newest P-frame” must never occur.

#### 2. `REV_REQUEST_IDR` — mandatory

On any gap, backlog purge, decoder error, reconnect, or stream-generation change:

- PC sends a high-priority `REQUEST_IDR`, rate-limited to roughly one request per 250–500 ms.
- Tablet sets `bootstrapPending=true`.
- Tablet calls `PARAMETER_KEY_REQUEST_SYNC_FRAME`.
- The next keyframe is prefixed with cached CSD and explicitly flagged.

Android documents that this parameter asks the encoder to produce a sync frame “soon.” [MediaCodec sync-frame API](https://developer.android.com/reference/android/media/MediaCodec).

Add a separate `FLAG_VIDEO_KEYFRAME`; do not overload “contains CSD” and “is independently decodable” into one bootstrap-only flag.

#### 3. One-second GOP — recommended safety net

Change `KEY_I_FRAME_INTERVAL` from two seconds to one. This bounds recovery if the request is lost, ignored, or delayed. It does not replace gap detection or IDR requests.

#### 4. Adequate bitrate floor — recommended quality/stability control

At the observed ~60 fps, 6 Mbit/s is too low for consistently clean 1280×800 high-motion video. Use approximately 10–12 Mbit/s CBR for that profile.

This reduces encoder stress and ordinary compression artifacts, but it cannot repair missing references. In fact, more bitrate without queue correction can increase transport pressure, so recovery correctness comes first.

### Why 6 Mbit/s became ~10.8 Mbit/s

The clamp is not a bitrate ceiling:

```kotlin
6_000_000.coerceIn(
    video.bitrateRange.lower,
    video.bitrateRange.upper,
)
```

It merely chooses a legal configuration value. If 6 Mbit/s lies in the advertised range, `KEY_BIT_RATE` receives exactly 6 Mbit/s. Android defines that key as an average bitrate, not a maximum. [`MediaFormat.KEY_BIT_RATE`](https://developer.android.com/reference/android/media/MediaFormat).

Two factors then explain the result:

1. **Confirmed mismatch:** the code requests 30 fps, while the live encoder emitted ~59.6 fps. The encoder is receiving nearly twice the assumed surface cadence.
2. **Inferred vendor behavior:** `KEY_BITRATE_MODE` is not set, so Huawei selects its default rate-control behavior, likely VBR. VBR may exceed the requested average significantly during complex video or when actual input cadence differs from the configured cadence.

The current `KEY_LOW_LATENCY` setting should not be relied on for encoding; Android documents that key as applying to decoders.

Recommended configuration:

- Query `encoderCapabilities.isBitrateModeSupported(BITRATE_MODE_CBR)`.
- Request ordinary `BITRATE_MODE_CBR`, not `CBR_FD`.
- Set `KEY_MAX_B_FRAMES=0`.
- Configure the true desired fps.
- For 30-fps View mode, set `KEY_MAX_FPS_TO_ENCODER=30`.
- For Monitor mode, configure 60 throughout.
- Log requested bitrate mode, configured bitrate/fps, output fps and rolling one-second/five-second actual bitrate.

Android exposes CBR/VBR capability querying explicitly. [EncoderCapabilities](https://developer.android.com/reference/android/media/MediaCodecInfo.EncoderCapabilities).

Use VBR only as a measured fallback if Huawei rejects or demonstrably mishandles CBR.

---

## 4. Protected video appearing black

### Diagnosis

This is a high-confidence platform diagnosis, not a decoder/color-conversion fault.

Android’s `FLAG_SECURE` prevents a window from appearing in screenshots or on nonsecure displays. Secure `SurfaceView` content and protected decoder buffers likewise appear blank on a nonsecure virtual display. [Android `FLAG_SECURE`](https://developer.android.com/reference/android/view/WindowManager.LayoutParams), [secure-display behavior](https://developer.android.com/reference/android/view/Display).

A MediaProjection virtual display is nonsecure. Creating a secure virtual display requires `CAPTURE_SECURE_VIDEO_OUTPUT`, which Android reserves for system components and does not make available to third-party applications. [Android virtual-display security](https://developer.android.com/reference/android/hardware/display/DisplayManager).

AOSP’s own screen-capture test expects black pixels where a secure layer exists. [SurfaceFlinger secure-layer test](https://android.googlesource.com/platform/frameworks/native/+/refs/heads/main/services/surfaceflinger/tests/ScreenCapture_test.cpp).

The diagnostic signature is decisive:

- Non-DRM UI and other apps mirror correctly.
- Only a video rectangle or protected application becomes black.
- The same H.264 decoder and NV12 renderer continue to display surrounding pixels correctly.

A decoder/color bug would generally affect the entire decoded frame or recur across ordinary sources.

### Boundary on a non-root device

What works:

- Normal Android UI and applications.
- Nonsecure SurfaceView/TextureView content.
- Web pages that do not request protected playback.
- SuperClone’s own UI.
- Camera2 front/back frames.
- Non-DRM local video players that use ordinary surfaces.

What cannot be captured:

- Widevine L1 playback routed through protected buffers.
- Any window using `FLAG_SECURE`.
- A secure SurfaceView.
- Banking/password/private screens that intentionally prevent screenshots.
- Other OEM/system protected surfaces.

There is no supported, legitimate third-party non-root mechanism to capture those pixels. SuperClone should not attempt root hooks, compositor modification, DRM downgrade, or protected-buffer extraction.

### Detection and UX

MediaProjection does not expose an application-level “this rectangle was blanked because it was secure” event on API 31. The encoded result simply contains black pixels. Therefore definitive detection is unavailable.

Recommended UX:

- Display a brief static note in View and Monitor mode: “Protected apps and DRM video may appear black.”
- Apply a conservative heuristic only when a stable, large near-black rectangle persists while surrounding pixels continue changing.
- Show: “This area is likely protected by Android and cannot be mirrored.”
- Say “likely,” not “detected,” because genuinely black video can trigger the same pixel pattern.
- Keep the stream active; do not present it as a connection or decoder failure.
- Never show this warning in Camera mode unless the camera itself has stopped, because Camera2 frames are owned by SuperClone and are not MediaProjection-secure content.

---

## Ranked recommendations by value and effort

| Priority | Recommendation | Value | Effort |
|---|---|---:|---:|
| P0 | Replace newest-P-frame dropping with decode-all/drop-output or flush-and-wait-for-IDR | Critical | Medium |
| P0 | Add bidirectional `REQUEST_IDR`, explicit keyframe flag, cached CSD bootstrap | Critical | Medium |
| P0 | Run a minimal shell-agent injection test on the exact MatePad | Very high | Low |
| P0 | Version `MSG_REV_CONTROL` and implement one authoritative cross-UI mode state machine | Very high | Medium |
| P1 | Correct actual fps, request CBR, set max-fps and one-second GOP | High | Low |
| P1 | Add the three explicit encoding profiles and borderless Monitor mode | High | Medium |
| P1 | A/B software versus hardware native60 decode under real forward drawing load | High | Medium |
| P1 | Add Huawei-hardened Accessibility/IME fallback | Medium-high | Medium |
| P1 | Add protected-content explanatory UX | Medium-high | Low |
| P2 | Feed fixed 720p30 RGB24 shared memory into the vendored softcam filter | High | High |
| P2 | Keep the camera encoder alive across front/back switching through a GL bridge | Medium-high | Medium-high |

No repository files were modified. The worktree still contains only the already-present untracked research brief.