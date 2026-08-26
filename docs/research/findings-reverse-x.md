# Reverse-direction video: tablet camera & tablet screen → Windows

Research basis: `docs/HANDOVER.md`, code exploration of `WindowsServer\Protocol.*`, `ConnectionManager.*`, `Main.cpp`, `AndroidClient` protocol/transport classes, plus verified Microsoft docs (`MFCreateVirtualCamera`, Windows-Camera VirtualCamera sample) and the community-proven VCamSample implementation. Confidence flags: **[confirmed]** = doc/source-verified, **[inferred]** = reasoning, needs a day-costing test before trust.

---

## 1. Where frames land on Windows

Ranked by (value ÷ effort+risk) under **zero certificate budget**:

### Rank 1 — Media Foundation Virtual Camera (`MFCreateVirtualCamera`) — viable *without* a paid cert

This is the surprise finding, so the requirements precisely:

- **API**: `MFCreateVirtualCamera(...)` in `mfvirtualcamera.h` / `mfsensorgroup.dll`, minimum OS **Windows 11 build 22000** [confirmed].
- The camera itself is a **custom camera media source** — a COM DLL implementing `IMFMediaSource`/`IMFMediaStream`, registered under `HKLM\SOFTWARE\Classes\CLSID\<guid>\InProcServer32` [confirmed — this is exactly how Microsoft's own VirtualCamera sample deploys it, via MSI registry keys].
- It is loaded in-process by the **Frame Server** and **Frame Server Monitor** services. Consequences:
  - **The DLL does NOT need Authenticode signing.** regsvr32 registration of an unsigned DLL works; VCamSample ships exactly this way and appears in the Windows Camera app, Edge/Chrome ImageCapture, OBS, Teams [confirmed]. One-time **admin elevation** needed for HKLM registration — same privilege class Omar already accepts for the test-signed IddCx driver install.
  - The DLL must live where Local Service/Local System can read it (not inside a user-profile dir) and must not carry Mark-of-the-Web [confirmed, common failure mode].
- Registration call shape: `MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_System|Session, MFVirtualCameraAccess_CurrentUser, friendlyName, sourceIdCLSID, categories, count, &cam)`. `Lifetime_System` persists until reboot/remove; `Access_CurrentUser` avoids needing admin at creation time. Apps see "…Windows Virtual Camera" appended to the friendly name [confirmed].
- The media source pulls frames from your feeder process over any IPC you like (named pipe/shared memory); the sample uses RPC for exactly this.
- Known wart: one report of Teams showing the virtual cam in local preview but not delivering to the far end [confirmed as reported; unverified whether still true in current Teams].

**Residual risks:** (a) Microsoft has an open proposal (WindowsAppSDK issue #5713, Aug 2025) to change virtual-camera registration to MSIX-based — today's HKLM COM path still works and no enforced MSIX/signature requirement exists as of now, but this could tighten in future Win11 builds **[inferred]**. (b) Whether Zoom/Teams fully deliver frames from unsigned sources should be smoke-tested with VCamSample binaries *before writing any code* — that test costs 30 minutes and de-risks the entire feature.

### Rank 2 — Plain window in SuperClone (Feature B landing spot)

Zero system integration: MF H.264 decoder → D3D11 texture → swap chain in an AppUi-style child window. Gives: viewing, and recording/share via OBS's "Window Capture" (WGC captures any window). Gives up: appearing as an enumerable *camera*, so Zoom/Teams can't pick it directly. This is the right first milestone regardless (see §6).

### Rank 3 — Legacy DirectShow filter (softcam-style)

Unsigned DLL registered via regsvr32 works [confirmed — DirectShow filter registration has no signature check]. But modern Teams and Zoom enumerate through **Media Foundation**, not DirectShow; a DShow-only filter is invisible to them and visible mainly to OBS. Strictly dominated by Rank 1 (same effort class, worse app coverage). Dead-end unless MFVC fails the smoke test.

### Rank 4 — Feeding OBS as host

Possible without writing a camera: ship an NDI sender (NDI SDK, free) + user installs OBS + DistroAV plugin, enables Virtual Camera, selects it in Zoom/Teams. Cost to Omar: two third-party installs and a running OBS session whenever he wants the camera. Only worth it if he already wants OBS in the loop; otherwise dominated by Rank 1.

### Dead outright

- **Kernel/UVC-gadget driver**: requires WHQL/attestation-signed kernel driver — dead with zero cert budget. Tablet side would need root/kernel USB gadget support anyway — impossible on locked HarmonyOS [confirmed].
- **Per-user MFVC with no HKLM access**: the media source *DLL registration* is machine-wide by design ("not possible to register in HKCU" [confirmed]); `Access_CurrentUser` scopes the *camera object*, not the COM registration. So the one-time admin step is unavoidable.

---

## 2. Android side — camera out

- **Least-copy path** [confirmed API surface, inferred perf]: `Camera2` (or CameraX `Preview`) output straight into `MediaCodec.createInputSurface()`. Frames go ISP→GPU→encoder buffer queue; never touches CPU. Do **not** use `ImageReader` + `writeToByteBuffer` — that's a full-frame CPU copy per frame.
- **Resolution/rate**: 1280×720@30 H.264 at ~4–5 Mbit/s is conservative and safe alongside the display client; 1920×1080@30 is realistic on the Snapdragon-class encoder. 60fps buys nothing for webcam use and doubles contention risk. **[inferred — verify with a concurrent decode+encode A/B]**
- **Conflict with existing pipeline**: hardware encode and decode are separate fixed-function blocks on Qualcomm SoCs, so MediaCodec concurrency itself is not the issue; thermal and memory-bandwidth sharing are. The existing pipeline is the product — gate the camera behind a toggle and measure display-path fps with camera on/off before trusting it. New manifest permissions needed: `CAMERA`; nothing else for camera mode.

## 3. Android side — tablet screen capture

- **`MediaProjectionManager.createScreenCaptureIntent()`** → system consent dialog **every session** (per-call reusable consent is API 34+; not available on this Android 12 base) [confirmed]. Since Android 11, capturing requires a **foreground service with `foregroundServiceType="mediaProjection"`**, which means a **persistent notification** [confirmed]. That's three user-facing costs: dialog click, notification, service lifetime management. None are avoidable at API 31.
- **Feedback loop**: yes, geometrically possible — if the PC's viewer window sits on the *same output the PC captures and streams back*, the tablet shows its own screen containing itself. The existing architecture already targets a *specific output* (`--display`), so the rule is simply: keep the mirror window off the captured/virtual display. Enforceable in code (position the window on the primary) rather than left to the user. When the tablet app itself is fullscreen-immersive, its own surface contributes nothing to the loop anyway.
- **HarmonyOS traps** [inferred, verify cheaply]: Huawei's aggressive permission/battery manager may kill the projection foreground service; vendor "PC Mode/Easy Projection" hooks may contend for projection. Test early: one `adb shell am start` + consent tap tells you more than more research.

## 4. Protocol & architecture

Facts from code: framing is direction-agnostic (`len/type/flags/seq`, `WindowsServer\Protocol.h:15-31`, mirrored in `Protocol.kt`), bidirectional types already exist (input up, ping both ways), and unknown types currently **kill the session** on both ends (`Protocol.cpp:285`, `ProtocolSession.kt:206`) — so adding types means touching both validators atomically.

Recommendation: **same session, new message types** (`MSG_REVERSE_VIDEO_FRAME 0x11`, plus a small `REVERSE_START/STOP` control pair carrying codec/resolution/bitrate in the HELLO_ACK style). Rationale:

- Transport selection, heartbeat, reconnect/preemption, and seq handling come free; a second socket duplicates ConnectionManager state machines.
- TCP is full-duplex; bulk frames upstream don't block pen events downstream at the byte level. The real hazard is the **writer path**: video writes must never sit ahead of input in a shared outbound queue. Android's `ProtocolSession` writer already has a priority notion (`isCritical` eviction, `ProtocolSession.kt:346`) — extend it: reverse-video frames droppable, input critical, as today.
- **Bandwidth reality-check**: over USB the tunnel is already the constraint (HANDOVER §5) — reverse video over adb will fight `adb install` and the 50 Mbit/s downstream; prefer Wi-Fi for reverse video, and expect the **Wi-Fi half-duplex airtime tax**: 42 Mbit/s down + 8–10 Mbit/s up share the same channel. Cap reverse bitrate (~4–8 Mbit/s CBR, 720p30) and consider auto-dropping reverse video while Drawing-mode streaming is active unless explicitly requested.

## 5. Decode on the PC

- Use **Media Foundation H.264 decoder MFT with `IMFDXGIDeviceManager` wrapping the existing shared D3D11 device** (the pattern already proven in `Encoder.cpp:183-196`). Output stays a D3D11 NV12 texture → VideoProcessor → RGB swap chain. No CPU copy anywhere.
- Latency: decode on Gen9 VDBox is ~1–2ms at 1080p **[inferred from the measured 1.4ms actual-decode figure on the tablet side and Gen9 spec]**; the drain-thread lesson from `VideoDecoder.kt` applies identically — drain on a dedicated thread or lose the frame interval.
- Competition with the encoder: Gen9's decode block is fixed-function and separate from the encode unit; the measured encoder cost (2–3ms) won't move measurably. The thing to watch is D3D11 context contention on the single shared device — serialize with the multithread-protect pattern already in `CaptureManager.cpp:355`.
- Simpler alternative (software MFT, no DXGI) is fine at 720p30 if device-manager plumbing fights back; don't gold-plate.

End-to-end reverse-path estimate: capture ≤16–33ms (frame-quantized) + encode 3–8ms + network 1–5ms + decode ~2ms + present 16ms ⇒ **~40–75ms**, perfectly acceptable for webcam/mirroring.

## 6. Sequencing and honesty

**Build order:**

1. **Feature B, smallest version**: MediaProjection → H.264 encode → new MSG type → MF decode → plain SuperClone window. This validates the entire reverse plumbing (protocol, decode, present) with zero Windows-integration risk, and is independently useful (OBS can Window-Capture it).
2. **Feature A, smallest version**: swap source to Camera2→`createInputSurface`. All receiver work is reused.
3. **System camera** (`MFCreateVirtualCamera`): first spend 30 minutes running **VCamSample's prebuilt flow** — register its DLL, check Zoom/Teams/OBS enumeration and delivery. If that passes, implement the media-source DLL fed by named-pipe from SuperClone. If Teams mangles it, decide whether OBS-only coverage is worth the remaining effort.

**Honesty section:**

- **Feature B is substantially already solved by scrcpy** — free, adb-based, ~35–70ms latency, recording built in, and it demonstrably works on this exact tablet (adb already drives it). Building the integrated version is justified only by single-app UX and the shared protocol; if Omar just occasionally needs to see the tablet screen, scrcpy tonight beats SuperClone-reverse in a month. Say this to him plainly and let him choose.
- **Feature A is genuinely worth building**: free alternatives (DroidCam etc.) are freemium/limited-resolution third-party stacks — exactly the category that drove him to build SuperClone. And the no-paid-cert path via `MFCreateVirtualCamera` is real, confirmed against Microsoft's sample and community deployments.
- Neither feature threatens the product *if* reverse video is strictly additive message types on a gated toggle, and Drawing-mode behavior is A/B-measured before and after — per HANDOVER §7, one change at a time, and never merge anything into the pen path in the same batch.