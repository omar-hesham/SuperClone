# Codex steps 5-6 implementation report

Date: 2026-08-27  
Branch inspected: `reverse-foundation`  
Scope: working-tree implementation only; no commit, reset, checkout, rebase, or other Git write was performed.

## Outcome

Implemented plan step 5 (Android consent-driven reverse capture) and step 6 (Windows reverse H.264 receiver/renderer), including the required production protocol gate. Windows Release x64 and Android debug builds are clean, and the final 120-second reverse-path gate passes.

## Step 5 - Android consent-driven reverse capture

- Added a `MediaProjection` foreground service and manifest declarations for media-projection foreground-service use.
- Added a selector-style `Mirror to PC` toggle in `MainActivity`.
- The toggle requests Android's system capture consent before starting. It never auto-starts after launch or from the persisted preference alone.
- The UI reflects the service's actual capture state. Disabling stops capture and sends a bounded reverse-control stop message.
- `ReverseCaptureService` owns the projection, capture pipeline, and reverse connection manager so rotation/activity recreation does not own the projection lifetime.
- `ReverseCapture` registers the projection callback before creating the virtual display and tears down codec, surface, display, projection, and drain thread on stop or projection revocation.
- H.264 selection queries AVC encoder capabilities, tries 1280x800 at 30 fps first, falls back through supported sizes, clamps a 6 Mbit/s target to the codec's bitrate range, and selects a supported profile/level conservatively.
- Codec config (SPS/PPS) is cached. Each new TCP session generation is primed with codec config and an IDR request before non-IDR access units are sent.
- The Android send queue is bounded and drops non-IDR video first under pressure. Reverse control messages have bounded flush support for clean stop signaling.
- Added `MSG_REV_CONTROL` (`0x13`) and explicit stop/error/revocation reason values without changing the forward media packet format.

## Step 6 - Windows reverse receiver and renderer

- Added role-aware `MSG_REV_CONTROL` dispatch through `Protocol` and `ConnectionManager`.
- Added `ReverseVideoSink`; the socket callback only parses/enqueues. A dedicated below-normal-priority worker owns decode, presentation, renderer messages, and teardown.
- The receiver queue is bounded to four access units and drops non-IDR units first while preserving a newest complete decodable boundary.
- Added `ReverseVideoReceiver` using Media Foundation H.264 decoding. It supports synchronous transforms and asynchronous transforms through `MF_TRANSFORM_ASYNC_UNLOCK` plus `NeedInput`/`HaveOutput` events, renegotiates after stream changes, and releases all samples/buffers on every path.
- Hardware decode uses a DXGI manager and NV12 surfaces directly. Software decode uploads NV12 to an NV12 D3D11 texture with decoder binding so the same zero-RGB-conversion presentation path is used.
- The receiver prefers Microsoft's software decoder for the reverse stream to avoid contention with the existing Intel Quick Sync forward encoder; hardware/asynchronous decoding remains a fallback.
- Added `ReverseRenderer` with an independent D3D11 device, multithread protection, video-processor NV12-to-BGRA composition, aspect-ratio letterboxing, resize handling, disconnected state, and the exact window title `SuperClone - Tablet`.
- Added a monitor feedback guard: renderer creation and window moves compare the selected output device with the configured captured virtual-display device name and suppress presentation if they match.
- The reverse sink is integrated into `Main.cpp`; connection/disconnection and reverse-control events update its state. `--test-reverse-sink` invokes the production receiver/renderer pipeline with a generated test pattern.
- Existing input injection, CompositionPin, capture pacing, and forward encoder parameters were not modified.

## Production gate

Command:

```powershell
.\x64\Release\SuperCloneServer.exe --test-reverse-sink --test-seconds 120 --wifi-port 0 --no-usb --console
```

The gate pre-encodes one real 1280x720/30 AVC GOP with the production encoder before the timed phase, then replays complete Annex-B access units beginning at a codec-config/IDR boundary. This keeps the timed receiver measurement on one deployed forward encoder plus the reverse decoder/renderer, matching the Android-originated reverse stream topology instead of inventing a second simultaneous PC encoder.

Final result:

```text
[reverse-gate-final] PASS duration=120.034s forward=59.958fps/11.8911Mbit/s encoder-p90=3.691ms reverse=3.00037Mbit/s sent=3601 received=3601 decoded=3533 presented=3533 decoder-errors=0 presentation-errors=0 pen=240.032samples/s worst-gap=187ms delivered=28812/sent=28812 all-delivered=1
```

Required gate conditions passed:

- 120.034 seconds completed.
- 3,601 reverse H.264 access units sent and received.
- 3,533 frames decoded and presented.
- Zero decoder errors and zero presentation errors.
- Forward pen input sustained 240.032 samples/s; all 28,812 generated samples were delivered.
- Existing forward encoder p90 was 3.691 ms, below the 4 ms threshold.

The run logged one 187 ms worst inter-sample scheduling gap on local sandbox loopback, but no samples were lost. The explicit acceptance criteria in the brief (at least 235 samples/s, all delivered, and encoder p90 at most 4 ms) all passed.

Protocol preflight also passed legacy-mode rejection, rejection/closure of reverse media on the forward-role connection, and the single-device admission guard.

## Build verification

Windows:

```powershell
& 'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe' SuperCloneServer.sln /t:Clean,Build /p:Configuration=Release /p:Platform=x64 /m
```

Result: PASS, 0 warnings, 0 errors.

Android:

```powershell
.\gradlew.bat clean assembleDebug --no-daemon --console=plain
```

Result: PASS, 38 tasks executed. The sandbox denied the Kotlin daemon's user-profile marker, so Gradle automatically fell back to in-process compilation and completed successfully. No APK was installed.

Additional verification: `git diff --check` passed apart from Git's informational CRLF conversion warnings. No deployed EXE was replaced and no running server was touched.

## Exact requested commit split

No commits were created. The working tree is ready to split as follows.

### Commit 1

Message:

```text
feat(android): add consent-driven reverse screen capture
```

Files:

- `AndroidClient/app/src/main/AndroidManifest.xml`
- `AndroidClient/app/src/main/java/com/superclone/client/MainActivity.kt`
- `AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt`
- `AndroidClient/app/src/main/java/com/superclone/client/ReverseCaptureService.kt`
- `AndroidClient/app/src/main/java/com/superclone/client/connection/ReverseConnectionManager.kt`
- `AndroidClient/app/src/main/java/com/superclone/client/protocol/Protocol.kt`
- `AndroidClient/app/src/main/java/com/superclone/client/protocol/ReverseProtocolSession.kt`

### Commit 2

Message:

```text
feat(windows): add reverse H.264 receiver and renderer
```

Files:

- `WindowsServer/Connection/ConnectionManager.cpp`
- `WindowsServer/Connection/ConnectionManager.h`
- `WindowsServer/Main.cpp`
- `WindowsServer/Protocol.cpp`
- `WindowsServer/Protocol.h`
- `WindowsServer/ProtocolGate.cpp`
- `WindowsServer/ProtocolGate.h`
- `WindowsServer/ReverseRenderer.cpp`
- `WindowsServer/ReverseRenderer.h`
- `WindowsServer/ReverseVideoReceiver.cpp`
- `WindowsServer/ReverseVideoReceiver.h`
- `WindowsServer/ReverseVideoSink.cpp`
- `WindowsServer/ReverseVideoSink.h`
- `WindowsServer/SuperCloneServer.vcxproj`
