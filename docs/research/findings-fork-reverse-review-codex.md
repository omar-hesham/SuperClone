Verdict: **do not merge the reverse stack as written.** It survives only verdict 5 narrowly. The fork itself says R0 has never been integration-tested end-to-end [in its HANDOVER](</C:/New folder (3)/hostinger/x/docs/HANDOVER.md:494>); I found multiple paths to black output, crashes, forward-pen stalls, and Android startup failure.

## Findings, ranked by severity

### Critical

1. **`bc93642` does not actually decode into the displayed texture and can crash on the first presentation.**

   - `ReverseVideoReceiver` allocates `m_DecodedTex`, but `ProcessOutput` writes into a CPU `IMFMediaBuffer`; nothing copies or converts that NV12 output into the BGRA texture [ReverseVideoReceiver.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/ReverseVideoReceiver.cpp:115>), [ReverseVideoReceiver.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/ReverseVideoReceiver.cpp:264>).
   - The receiver texture is created on `captureMgr.GetDevice()`, while `ReverseRenderer` creates a different D3D device [Main.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Main.cpp:320>), [ReverseRenderer.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/ReverseRenderer.cpp:80>). No shared handle exists. `CreateShaderResourceView()` should therefore fail, after which `pSRV->Release()` dereferences null [ReverseRenderer.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/ReverseRenderer.cpp:237>).
   - Every drain attempt leaks the local `pOutBuf` reference [ReverseVideoReceiver.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/ReverseVideoReceiver.cpp:222>).
   - `MF_E_TRANSFORM_STREAM_CHANGE` is detected but the new output type is never applied with `SetOutputType()` [ReverseVideoReceiver.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/ReverseVideoReceiver.cpp:234>).
   - Hardware MFTs are asynchronous, but the code neither unlocks the MFT nor consumes `METransformNeedInput`/`METransformHaveOutput` events. Microsoft explicitly requires those mechanics for hardware MFTs: [hardware MFT requirements](https://learn.microsoft.com/en-us/windows/win32/medfound/hardware-mfts), [async unlock](https://learn.microsoft.com/en-us/windows/win32/medfound/mf-transform-async-unlock).

2. **Reverse traffic directly regresses the forward pen path.**

   Reverse AUs use the existing forward `ProtocolSession`, enter the same 256-entry pen/control queue, and are marked `neverDrop` [ProtocolSession.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/protocol/ProtocolSession.kt:159>), [ProtocolSession.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/protocol/ProtocolSession.kt:330>). When full, the encoder drain thread blocks in `put()` while holding `writeEnqueueLock`; the UI pen sender then blocks behind it.

   On Windows, reverse decode/render runs synchronously inside the socket reader callback [Protocol.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Protocol.cpp:241>), [Main.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Main.cpp:355>). A large AU or slow decoder therefore delays the next pen message and heartbeat. This is the exact opposite of the dedicated-drain-thread verdict.

3. **The Android capture lifecycle is invalid for the declared target SDK 34.**

   The manifest adds permissions but declares no service [AndroidManifest.xml](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/AndroidManifest.xml:7>). There is also no `MediaProjection.Callback` before `createVirtualDisplay()` [ReverseCapture.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:88>).

   Android requires a running `mediaProjection` foreground service, and target-34 apps must register the callback or `createVirtualDisplay()` throws. See the [official MediaProjection guide](https://developer.android.com/media/grow/media-projection) and [API reference](https://developer.android.com/reference/android/media/projection/MediaProjection).

   Additional blockers:

   - `AVCLevel31` is hard-coded for approximately 1840×1200@30 without querying codec capabilities [ReverseCapture.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:55>); that format exceeds H.264 Level 3.1 limits.
   - `start()` reports no success/failure, yet `MainActivity` always sets “Reverse capture ON” [MainActivity.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/MainActivity.kt:635>).
   - “Connected” is inferred from `connectionManager != null && surfaceActive`, which is also true while disconnected [MainActivity.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/MainActivity.kt:105>). Consequently, the disconnected status-bar action no longer reliably opens Wi‑Fi settings; meanwhile the status view is hidden during streaming, making the documented connected tap unavailable.

4. **Wi‑Fi remains unauthenticated while feeding network-controlled H.264 into a decoder.**

   The listener is still `0.0.0.0` [ConnectionManager.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Connection/ConnectionManager.cpp:52>), and HELLO validates only magic/version/role/codec—no token or device identity [Protocol.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Protocol.cpp:94>). Any LAN peer can replace a Wi‑Fi session, inject pen events, receive the PC stream, or feed the decoder arbitrary H.264.

### High

5. **There is no role-aware session registry.**

   The fork avoided a second reverse connection by multiplexing everything over the one forward session. `ConnectionManager` still explicitly owns one active session [ConnectionManager.h](</C:/New folder (3)/hostinger/x/WindowsServer/Connection/ConnectionManager.h:13>), and any same-transport connection replaces it [ConnectionManager.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Connection/ConnectionManager.cpp:159>).

   This prevents current forward/reverse cross-wiring only by coupling both directions completely. Reverse cannot connect independently, use another transport, recover independently, or fail without risking the pen session.

6. **Initial SPS/PPS forwarding is a good attempt, but reconnect recovery is broken.**

   Android correctly forwards `BUFFER_FLAG_CODEC_CONFIG` before initial media data [ReverseCapture.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/ReverseCapture.kt:143>), consistent with the [MediaCodec CSD contract](https://developer.android.com/reference/android/media/MediaCodec).

   However:

   - Config and IDR are separate, despite `FLAG_VIDEO_CONFIG` documenting “SPS/PPS and IDR” together.
   - `sentConfig` is never reset when the TCP/server session reconnects.
   - No cached CSD is resent, no forced IDR is requested, and every reverse sequence number is zero [ProtocolSession.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/protocol/ProtocolSession.kt:159>).
   - There is no PTS, stream generation, format, rotation, or source-state metadata.
   - PC timestamps incoming frames with local `MFGetSystemTime()` and incorrectly declares a 60-fps duration for a 30-fps source [ReverseVideoReceiver.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/ReverseVideoReceiver.cpp:179>).

7. **PC threading and teardown are unsafe.**

   The window is created on the main thread, but its message loop is run on a detached different thread [Main.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Main.cpp:327>). Win32 messages belong to the creating thread’s queue, so this is not a valid “own message thread.”

   The detached thread captures the stack-owned renderer by reference, and shutdown destroys the renderer before stopping the connection that can still call it [Main.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Main.cpp:720>). Decoder cleanup can race an in-flight callback.

8. **`f4004f5` and `641772b` combine into a Wi‑Fi-only reconnect loop.**

   The tablet’s raw localhost probe closes every non-USB session whenever the ADB tunnel exists [ConnectionManager.kt](</C:/New folder (3)/hostinger/x/AndroidClient/app/src/main/java/com/superclone/client/connection/ConnectionManager.kt:109>). Under PC “Wi‑Fi only,” the client repeatedly:

   `Wi‑Fi connects → probe sees USB tunnel → closes Wi‑Fi → USB is rejected by policy → Wi‑Fi reconnects`.

   Also, `641772b` calls the truncating `settings::Save()` directly from the UI thread [AppUi.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/AppUi.cpp:257>), while the pipeline can save concurrently [Settings.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Settings.cpp:60>).

### Medium

9. **`c81449e` is useful instrumentation, but its “real age of every transmitted AU” claim is overstated.**

   The encoder-side `ReadyAu.readyTick` is good [Encoder.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Encoder.cpp:557>). The `Main.cpp` accounting:

   - Omits legitimate 0-ms samples because it counts only `if (auAgeMs)`.
   - Measures age before the potentially blocking send, not at send completion.
   - Leaves `frameAcquireTick` stale for cursor-only refreshes [Main.cpp](</C:/New folder (3)/hostinger/x/WindowsServer/Main.cpp:589>).

## Five-verdict scorecard

| Verdict | Result |
|---|---|
| Role-aware `SessionRegistry` | **Fail.** One multiplexed session remains; no role, DeviceId, epoch, or independent lifecycle. |
| Pairing token in HELLO | **Fail.** Listener and HELLO remain unauthenticated. |
| SPS/PPS + PC drain thread | **Partial initial CSD; overall fail.** No reconnect CSD/IDR recovery and no PC drain worker. |
| Zero forward-path regression | **Fail.** Shared queue/socket plus synchronous decoder, UI regression, and transport livelock. |
| Atomic unknown-type support | **Narrow pass.** `0x11` and the video-size validator changed on both sides in `5b47e30`; however, no capability/version negotiation means a mixed old/new deployment still kills the session. |

## What is worth retaining

No complete reverse commit is safe to merge as-is. The genuinely reusable hunks are:

- `c81449e`: `ReadyAu` plus the optional `outAuAgeMs` changes in `Encoder.h/.cpp`, as a narrowly defined “MFT-ready to caller” metric.
- `5b47e30`: the `MSG_REV_VIDEO_FRAME = 0x11` constants and receive-size whitelist on both platforms.
- `641772b`: the transport radio layout, `StatusBoard` field, and settings serialization, after removing the UI-thread save race.
- `0b632bf`: the architectural skeleton `MediaProjection → Surface encoder → dedicated encoder drain`; it needs lifecycle, service, capability, CSD/reconnect, and transport changes before becoming mergeable.
- `bc93642`: only the shader strings and letterbox geometry are salvageable. The receiver, device ownership, message thread, and resource lifetime require replacement.

## Concrete merge order

1. **Instrumentation first.** Selectively apply `c81449e`’s `Encoder.h/.cpp` hunks. Correct the `Main.cpp` measurement to timestamp send completion, count zero-age AUs, and reset the acquisition tick for cursor refresh. Establish the forward drawing baseline before any reverse code.

2. **Protocol/session foundation as a new canonical commit.** Add HELLO v2 capability negotiation, `role`, persistent `DeviceId`, session epoch, and pairing token. Implement `SessionRegistry[DeviceId][FORWARD|REVERSE]`. Android gets a separate reverse connection/session and bounded video queue; the existing forward pen writer remains untouched.

3. **Apply only the safe `5b47e30` primitives**—`0x11`, maximum-size validation, and reverse-session dispatch—inside that atomic protocol commit. Do not take its existing `ConnectionManager`, `Main.cpp`, or `sendRevVideoFrame()`-through-forward-session hunks.

4. **Synthetic reverse-load gate.** Run reverse at 8 Mbit/s while drawing, including reconnects and mixed-version rejection. Require forward pen rate/worst-gap and encoder p90 to remain within the pre-change numerical baseline before proceeding.

5. **Adapt `0b632bf`, not cherry-pick it.** Add a declared `mediaProjection` foreground service, `onStop()` cleanup, explicit connected state, a visible privacy control, codec-capability selection, cached CSD, forced IDR on each new generation/session, PTS/generation metadata, bounded frame dropping, rotation resize, and failure-returning `start()`.

6. **Rewrite `bc93642` around one D3D device and a real receiver worker.** The window must be created and pumped on its owning thread; the decoder must honor synchronous versus asynchronous MFT contracts and output-sample flags, accept stream changes, produce an actual NV12/BGRA texture, and publish only the newest complete frame. Stop/join the reverse session before destroying decoder/renderer resources.

7. **Merge transport control separately.** Selectively apply `641772b`, centralizing settings writes. Do not cherry-pick `f4004f5`; reimplement USB-return handling on the server’s ADB-ready event or via a policy-aware negotiated probe. Test Auto/USB/Wi‑Fi with the cable continuously present.

8. **Final gates:** unauthenticated Wi‑Fi rejection, second-tablet rejection, forward/reverse loss independence, server restart with CSD+IDR recovery, permission revocation, lock/screen-off, rotation, feedback-loop guard, 30-minute thermal run, and forward-only A/B regression.

The common code base is `f411269`; canonical `dev` has changed only documentation since then. During conflict resolution, do not accept whole fork files—the reverse commits were developed after unrelated launcher, transport, and `482ebbe` pressure-gamma changes.

I made no file changes and did not run builds because builds would write artifacts. The fork already had untracked `countersender.obj`; canonical gained an untracked `docs/plans/` directory during the review, which I did not create.