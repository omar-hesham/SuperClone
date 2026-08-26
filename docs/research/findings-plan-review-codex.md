# Verdict

Do not approve the plan as written. The core reverse-video architecture is plausible, but four assumptions can waste most of the schedule:

1. DirectShow compatibility is tested far too late.
2. New Teams compatibility is not actually established.
3. The existing connection manager cannot safely distinguish two roles or two tablets.
4. R4 deliberately degrades the proven drawing path, contradicting the project’s primary invariant.

The right decision is a gated rewrite: spend Day 0 validating both the product need and the DirectShow route, then proceed only if those gates pass.

## Criticisms ranked by damage prevented

1. **Move the DirectShow compatibility matrix before R0.** This can prevent 10–18 days being spent on a camera device that Teams cannot consume.
2. **Run a scrcpy + OBS bake-off before building anything.** This may eliminate most of the project.
3. **Replace the single-session admission model with paired, role-specific sessions.** Otherwise reconnects or a second tablet can cross-wire or terminate the wrong stream.
4. **Remove automatic forward downgrade.** Reverse mode must yield to the already-proven drawing product, not degrade it.
5. **Specify the virtual-camera IPC, formats and multi-consumer semantics.** “Named ring + dumb reader” is currently several critical design decisions short of implementable.
6. **Add Android permission, rotation, revocation and process-lifetime state machines.**
7. **Replace subjective and ten-minute gates with reproducible latency, thermal and fault tests.**
8. **Re-estimate after the two Day-0 gates.** 12–18 days is a best-case demo estimate, not a hardened feature estimate.

## 1. Sequencing

R3 is much too late for the load-bearing assumption. The first work should be two independent half-day spikes.

### Gate A: is the feature worth building?

Test current scrcpy for:

```powershell
scrcpy --video-source=camera --camera-facing=front --camera-size=1920x1080 --camera-fps=30 --no-audio
scrcpy --video-source=camera --camera-facing=back --camera-size=1920x1080 --camera-fps=30 --no-audio
scrcpy --max-size=1600 --max-fps=30 --no-audio
```

Then capture its window in OBS, start OBS Virtual Camera, and test Zoom, new Teams and Chrome. Current scrcpy supports camera mirroring on Android 12+, but Windows webcam output is not native—the direct webcam sink remains Linux/V4L2 only. [scrcpy camera documentation](https://github.com/Genymobile/scrcpy/blob/master/doc/camera.md), [V4L2 limitation](https://github.com/Genymobile/scrcpy/blob/master/doc/v4l2.md).

If that workflow is acceptable, stop. At most build launcher automation and an OBS profile. Do not duplicate scrcpy’s capture, encoder, transport, reconnection and camera-selection work.

### Gate B: does a DirectShow-only filter work in every target?

Build upstream softcam unchanged in x64 and Win32, register both, and feed a deterministic pattern containing:

- A large incrementing frame number.
- A monotonic timestamp.
- Motion in every frame.
- 1280×720 at 30 fps first.
- 1920×1080 at 30 fps second.

Test these exact cases:

1. Zoom in both `Auto` and forced `Direct Show` capture modes.
2. New Teams pre-join preview and an actual meeting observed from a remote participant.
3. Current Chrome using a minimal `getUserMedia()` page.
4. OBS Video Capture Device.
5. Zoom and OBS—or Teams and Chrome—opening the camera concurrently.
6. Producer stop/restart while consumers stay open.
7. Consumer restart while the producer stays open.
8. x86 GraphStudioNext and x64 GraphStudioNext for registry-view sanity.
9. Windows Camera/Camera Settings not enumerating it, as the expected negative result.

Record Windows build, application version and bitness. “Appears in the list” is insufficient: the counter must advance, and a remote meeting participant must receive it.

The gate must require every product in the stated feature promise. R3’s current “Zoom + Chrome” exit gate silently permits Teams failure despite Teams being a named requirement.

Only after both Day-0 gates pass should the order be:

1. Role-aware dual-session scaffolding under synthetic reverse traffic.
2. Screen → PC window.
3. Camera → PC window.
4. Existing synthetic filter connected to real decoded frames.
5. Rotation, recovery, installer and compatibility hardening.
6. Optional adaptation.

## 2. Does DirectShow still work?

The answer is mixed; the blanket assumption that all three applications accept DirectShow-only sources is not yet verified.

| Application | Evidence | Confidence |
|---|---|---:|
| Zoom desktop | Yes, it is not Media-Foundation-only. Zoom’s current Windows settings explicitly offer `Auto`, `Direct Show`, and `Media Foundation` as capture methods. | High: ~95% enumeration, ~85% that unmodified softcam’s RGB24 works |
| Chrome | Yes. Current Chromium first enumerates Media Foundation devices, then explicitly augments the list with DirectShow-only devices and can instantiate its DirectShow backend. | High: ~95% enumeration |
| New Teams | Microsoft documents selectable virtual cameras, but does not document whether arbitrary DirectShow-only filters are supported by the current new-Teams media engine. | Medium/unknown: ~60% until tested |
| OBS | Yes; its Windows capture plugin and Windows virtual-camera implementation remain DirectShow-based. | Very high |

Sources: [Zoom capture-method documentation](https://support.zoom.com/hc/en/article?id=zm_kb&sysparm_article=KB0066515), [current Chromium Windows capture source](https://chromium.googlesource.com/chromium/src/+/HEAD/media/capture/video/win/video_capture_device_factory_win.cc), [Microsoft’s Teams virtual-camera troubleshooting](https://support.microsoft.com/en-us/teams/free/troubleshoot/troubleshoot-video-camera-microsoft-teams-free), [current OBS virtual-camera registration](https://github.com/obsproject/obs-studio/blob/master/build-aux/steam/scripts_windows/install.bat).

On this PC I confirmed Chrome 151.0.7922.174 is installed. Zoom, Teams and OBS were not found by the installed-application checks, so an honest current-machine matrix has not yet been completed.

Two strategic corrections follow:

- `MFCreateVirtualCamera` is not a fallback on this machine. Microsoft’s sample requires Windows 11 build 22000; build 19045 cannot use it. [Microsoft Virtual Camera sample](https://github.com/microsoft/Windows-Camera/blob/master/Samples/VirtualCamera/README.md).
- “Chrome dropping DirectShow is low risk” is too optimistic. Windows 10 itself passed general end of support in October 2025, although Chrome still supports it with no published deprecation date. Application compatibility risk should therefore be medium and re-tested after major updates. [Windows 10 lifecycle](https://support.microsoft.com/en-us/windows/deployment/updates-lifecycle/windows-10-support-has-ended-on-october-14-2025), [Chrome requirements](https://support.google.com/chrome/a/answer/7100626).

## 3. softcam versus UnityCapture

This is not a coin flip. softcam is the better base.

| Criterion | softcam | UnityCapture |
|---|---|---|
| Licence | MIT, including its vendored Microsoft base classes | Filter MIT; Unity plugin zlib |
| Maintenance | 249 commits; VS2022 support; 2025 release and current unreleased work | 35 commits; last notable documented update around April 2023 |
| x86/x64 | Explicitly supports both registry views and cross-bitness communication | Builds both, using separate architecture-specific CLSIDs |
| Output formats | RGB24 only, one active width/height/fps capability | RGB24 and ARGB32; no NV12/YUY2 |
| Feeder API | Small purpose-built sender API | Designed around a Unity D3D11 plugin |
| Complexity | Small and close to the required design | Resizing, mirroring, alpha, Unity texture handling and worker conversions |
| Verdict | Fork this | Wrong abstraction for SuperClone |

softcam’s current implementation advertises only `MEDIASUBTYPE_RGB24`; UnityCapture advertises RGB24/ARGB32. [softcam source](https://github.com/tshino/softcam/blob/main/src/softcamcore/DShowSoftcam.cpp), [softcam project and x86/x64 instructions](https://github.com/tshino/softcam), [UnityCapture source](https://github.com/schellingb/UnityCapture/blob/master/Source/UnityCaptureFilter.cpp).

That exposes a flaw in the plan: the proposed NV12→BGRA path does not match unmodified softcam. RGB24 costs approximately:

- 83 MB/s at 720p30.
- 187 MB/s at 1080p30.

That may be acceptable, but it must be measured on this older Dell while forward drawing is active.

Recommended implementation:

- Fork softcam.
- Initially advertise only the one format proven by the Day-0 matrix—probably 1280×720@30 RGB24.
- Have the SuperClone producer perform all resizing, rotation and conversion.
- Keep the filter’s frame path to “copy newest complete frame, timestamp, return.”
- Use a versioned shared-memory header with fixed-width types, format, stride, dimensions, generation, sequence and producer state.
- Do not use one global read index. Every Zoom/Teams/Chrome filter instance must independently read the newest slot; otherwise two simultaneous consumers steal frames from one another.
- Restrict the mapping ACL to the current user and validate every length before copying, because this DLL executes inside Zoom/Teams/Chrome.

The reader can be simple, but it cannot be trivial: it still owns COM lifetime, allocator negotiation, media types, timestamps, shutdown, producer disappearance and multiple simultaneous instances.

OBS is the third option, but as an external supported dependency—not vendored code. Its Windows virtual camera already uses an NV12 shared-memory queue, but OBS is GPL and much larger than the required component. [OBS virtual-camera source](https://github.com/obsproject/obs-studio/blob/master/plugins/win-dshow/virtualcam.c).

## 4. Second sockets on the existing listeners

The narrow claim is true: two TCP connections on ports 8080/8081 add no new firewall port.

The broader fault-isolation claim is false:

- Listener shutdown, process crashes, firewall blocking and admission bugs remain shared.
- The current server owns one global active session, explicitly documented in [ConnectionManager.h](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/Connection/ConnectionManager.h:13>).
- Its present policy lets USB or a same-transport reconnect replace that one session in [ConnectionManager.cpp](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/Connection/ConnectionManager.cpp:135>).
- HELLO currently validates one generic client role in [Protocol.cpp](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/Protocol.cpp:108>).

Adding one role byte without replacing that ownership model will close the wrong socket.

Required design:

```text
Listener 8080 / Listener 8081
            │
        HELLO classifier
            │
   SessionRegistry keyed by DeviceId
       ├── FORWARD session
       └── REVERSE session
```

HELLO needs at least:

- Protocol version.
- Role.
- Persistent random `DeviceId`.
- Connection/session epoch.
- Pairing nonce or authenticated token.
- Codec/source capabilities.

Admission rules must be explicit:

- A same-role reconnect replaces only that role.
- Forward loss does not close a camera reverse session.
- Reverse loss never affects pen input or forward encoding.
- Reverse may connect first in a documented standalone state.
- Forward USB plus reverse Wi-Fi must be allowed; current global USB-preempts-Wi-Fi policy cannot be reused.
- A second tablet is rejected unless multi-tablet support is intentionally implemented.
- Forward from tablet A and reverse from tablet B must never be combined.

ADB cannot identify the tablet from the accepted peer address: USB tunnels arrive from loopback. Identity must therefore be in the authenticated handshake.

“Same port” also does not mean “zero security surface.” The Wi-Fi listener binds `0.0.0.0`; without authentication, another LAN client could inject a fake camera feed that then appears in Zoom. Pairing and shared-memory ACLs are mandatory.

## 5. Missing or incorrect details

### Forward-path priority

R4’s automatic switch to Viewing mode contradicts both “zero forward regression” and the actual product priority. The existing system’s measured forward path is the known-good drawing product; capture/encode/transport are already about 3 ms of a roughly 40 ms path [HANDOVER.md](</C:/New folder (3)/hostinger/Screen clone/docs/HANDOVER.md:158>).

Reverse must shed bitrate, resolution or fps first. If the user wants to sacrifice drawing quality, make that an explicit temporary choice and restore the previous mode afterward.

### Android service declaration

The proposed service is incomplete. With target SDK 34, shown in [build.gradle.kts](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/build.gradle.kts:13>), it needs:

- `CAMERA`.
- `FOREGROUND_SERVICE`.
- `FOREGROUND_SERVICE_CAMERA`.
- `FOREGROUND_SERVICE_MEDIA_PROJECTION`.
- A service declaring `foregroundServiceType="camera|mediaProjection"`.

Camera mode cannot run under a service declared only as `mediaProjection`. Also, `createInputSurface()` belongs to `MediaCodec`, not Camera2.

The existing Activity is hard-locked to landscape in [AndroidManifest.xml](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/AndroidManifest.xml:17>), which the plan does not reconcile with reverse-screen rotation.

### Rotation and camera orientation

Rotation is a stream reconfiguration, not a window-resize detail. Define:

- Camera sensor orientation.
- Front-camera mirroring policy.
- Display rotation.
- Encoded versus display dimensions.
- Letterboxing/cropping policy.
- A new stream generation.
- Codec teardown/reconfigure, fresh SPS/PPS and mandatory IDR.
- Monotonic PTS across—or explicitly reset per—generation.

For camera compatibility, standard 1280×720 should be the first virtual-camera format. Keep 1280×800 for the screen window, not as the webcam default.

### Protocol completeness

`REV_START` and `REV_FRAME` are insufficient. Add:

- Start ACK/rejection with negotiated profile.
- Codec configuration message.
- Access-unit PTS.
- Stream generation.
- Rotation, mirror and colour metadata.
- Source-state/error message.
- Permission-required and permission-revoked states.
- Explicit stop ACK.
- Bounded one- or two-frame receiver queue.
- Drop-until-IDR recovery when late.
- `KEY_MAX_B_FRAMES=0`.
- Prefer a one-second GOP; two seconds is unnecessarily slow for recovery.

R0 should send synthetic reverse traffic at the real 6–8 Mbit/s while drawing, not merely keep two idle sockets connected.

### Capture feedback loop

Dragging the PC reverse window onto the forward-captured virtual display closes this cycle:

```text
PC virtual display → tablet → MediaProjection → PC reverse window
          ↑______________________________________________|
```

Do not document this as user error. Detect the window’s monitor and:

- Auto-move it to a noncaptured output, or
- Suppress its preview while camera/shared-memory delivery continues, or
- Mark the forward tablet surface secure so MediaProjection blanks it, after a HarmonyOS hardware test.

Also handle monitor hot-plug and the captured display changing identity.

### Revocation, lock and service death

Implement explicit state transitions for:

- `MediaProjection.Callback.onStop()`.
- Camera `onDisconnected()` and `onError()`.
- Android camera privacy toggle.
- App backgrounding.
- Tablet lock/screen-off.
- HarmonyOS killing the service or process.
- Producer restart.

On loss, release camera/projection/codec resources, tell the PC why the source stopped, and have the virtual-camera filter continue clocking a black “Tablet disconnected” frame. Never hang a consumer’s `FillBuffer`.

Persisting the PC radio selection must not automatically restart screen or camera capture after reboot. Persist preference only; actual capture needs an explicit privacy-sensitive start and, for MediaProjection, new user consent.

### Audio

I agree with excluding a Windows virtual audio endpoint from the MVP. A selectable Windows camera does not need to provide audio; Zoom/Teams can use the PC microphone.

However, describe it as an MVP scope choice, not as “tablet audio is impossible.” Current scrcpy can capture microphone/audio on Android 12, and OBS can combine sources. That is a viable fallback if tablet audio later becomes important. [scrcpy audio documentation](https://github.com/Genymobile/scrcpy/blob/master/doc/audio.md).

### Virtual-camera installation

The registered DLL must live in a stable installation directory, not the deletable `SuperClone\` package, because COM registration stores its absolute path.

Registration repair must verify:

- Both 32-bit and 64-bit registry views.
- DLL path exists.
- Correct CLSID/friendly name.
- `CoCreateInstance` succeeds.
- The filter enumerates in an architecture-matched test process.

Do not silently elevate and re-register on every launch. Offer an explicit Repair Camera action and an explicit uninstaller.

The risk register also misstates prior evidence: the handover says dismissed Windows Firewall prompts created permanent BLOCK rules; it does not say group policy wiped registration or firewall rules [HANDOVER.md](</C:/New folder (3)/hostinger/Screen clone/docs/HANDOVER.md:245>).

### Measurement gates

Replace “perceived ≤150 ms” with:

- Glass-to-glass p50/p95 from a high-speed camera or visible source timer.
- Capture-to-present p50/p95 using source PTS.
- 30-minute thermal test, not ten minutes.
- Forward fps, PC encoder p50/p95, pen samples/s and worst-gap tolerances.
- Reverse queue high-water and maximum frame age.
- CPU/GPU usage and tablet thermal state.
- Producer/consumer reconnect tests.

“Zero regression” needs a numerical tolerance and repeated A/B runs. Noise will otherwise make it either impossible or meaningless.

## 6. Estimate and build decision

Twelve to eighteen days is plausible only for a favorable demo where upstream softcam works unchanged, Teams happens to accept it, rotation is ignored, one consumer is tested, and R4 is cut.

A more honest single-developer estimate after the Day-0 gates is:

| Work | Working days |
|---|---:|
| scrcpy and DirectShow decision gates | 1 |
| Session ownership, identity, protocol and synthetic load | 3–5 |
| Screen capture and PC window | 4–6 |
| Camera source, permissions and orientation | 3–5 |
| softcam fork, IPC, x86/x64 installer | 5–9 |
| Revocation, reconnect, loop guard, thermal and compatibility QA | 4–7 |
| Optional adaptation | 2–4 |
| **Total** | **20–36** |

That excludes waiting for Omar’s real acceptance test. The repository’s own rule is that nothing is promoted or tagged until he has tested it; that cannot be compressed into a coding estimate.

My build recommendation is:

- **Do not build tablet-screen mirroring** unless the SuperClone-integrated UX is independently valuable. scrcpy already owns this problem.
- **Do not build a new camera transport** if scrcpy + OBS is operationally acceptable.
- **Build only the distinctive part**—a direct “SuperClone Camera” without OBS—if softcam passes the full Day-0 matrix, including new Teams remote delivery.
- If Teams fails while Zoom and Chrome pass, either formally scope Teams out or make OBS the required compatibility bridge. Do not spend the remaining phases hoping integration work will change an application-enumeration failure.

The plan has good instincts—separate TCP flow control, source abstraction, one-change commits and no audio MVP—but those survive only inside this gated sequence.