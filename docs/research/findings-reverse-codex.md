# Reverse-direction video: technical answer

Research checked on 2026-08-26. No repository files were modified.

## Executive decision

This is feasible on the existing hardware at 720p30 or 1080p30. The signing budget does **not** block a Windows 11 native virtual camera: `MFCreateVirtualCamera` is a user-mode Media Foundation path, not a camera driver. It does require an elevated, machine-wide installation of the custom media-source COM DLL and non-trivial Frame Server IPC.

Recommended product order:

1. Build an isolated tablet→PC transport, H.264 decoder, and ordinary Windows viewing window.
2. Add the tablet camera first; expose it through OBS initially.
3. Add native `MFCreateVirtualCamera` only after the video path is measured and stable.
4. Do not build screen mirroring unless SuperClone integration is specifically valuable: current scrcpy already does it well.

Do not place reverse video on the existing latency-sensitive session. Use a second TCP connection so upstream congestion, encoder stalls, reconnects, or malformed frames cannot regress pen input or PC→tablet video.

```text
Camera2 ─────────────┐
                     ├─> MediaCodec H.264 ─> dedicated uplink TCP
MediaProjection ─────┘                          │
                                               v
                                MF H.264 decoder / D3D11 NV12
                                      │          │
                                      │          ├─> SuperClone window
                                      │          ├─> direct recording/remux
                                      │          └─> MF virtual-camera bridge
                                      │
                                      └─> OBS Window Capture for the MVP
```

## 1. Windows: where the frames should land

### Ranked options

| Rank | Destination | Certificate/signing cost | What Omar gets | Verdict |
|---|---|---|---|---|
| 1 | SuperClone window, optionally captured by OBS | None | Immediate Feature B; OBS can turn it into a webcam | Build first |
| 2 | OBS Virtual Camera host | OBS installation and one-time elevated virtual-camera registration; no SuperClone certificate | Enumerates in Zoom, Teams, Discord, etc. | Best Feature A MVP |
| 3 | Media Foundation virtual camera with `MFCreateVirtualCamera` | No driver certificate; elevated HKLM COM installation | Native “SuperClone Camera” device | Best final product, higher effort |
| 4 | Legacy DirectShow source filter | No driver certificate; normally elevated COM/filter registration | Works in many desktop programs | Viable, but inferior on Windows 11 |
| 5 | NDI/WebRTC/browser | Extra applications or integration; still not inherently an OS camera | Window/browser/NDI source | Only if that ecosystem is already wanted |
| 6 | AVStream/UMDF/stub camera driver | Production driver signing/WHQL required | Real PnP camera | Dead at the current budget |
| 7 | Android UVC gadget | Requires vendor kernel, Gadget HAL, ROM/init and SELinux work | Driverless USB webcam | Dead on this locked API-31 tablet |

### Media Foundation Virtual Camera: the correct native route

Use:

```cpp
MFCreateVirtualCamera(
    MFVirtualCameraType_SoftwareCameraSource,
    MFVirtualCameraLifetime_System,
    MFVirtualCameraAccess_CurrentUser,
    L"SuperClone",
    L"{CUSTOM-MEDIA-SOURCE-CLSID}",
    nullptr, 0,
    &virtualCamera);
virtualCamera->Start(nullptr);
```

Confirmed requirements:

- Minimum Windows build is 22000.
- `MFVirtualCameraAccess_CurrentUser` creates a camera scoped to Omar’s account and does not itself require elevation.
- `AllUsers` requires administrator privileges.
- With no category list, Windows registers it under `KSCATEGORY_VIDEO_CAMERA`, `KSCATEGORY_VIDEO`, and `KSCATEGORY_CAPTURE`.
- UWP and packaged applications need the `webcam` manifest capability. Microsoft does **not** state that package identity is mandatory for an ordinary unpackaged Win32 caller. [Microsoft’s `MFCreateVirtualCamera` reference](https://learn.microsoft.com/en-us/windows/win32/api/mfvirtualcamera/nf-mfvirtualcamera-mfcreatevirtualcamera)

What still requires elevation is installation of the custom `IMFMediaSource` DLL. Microsoft’s sample registers its CLSID under:

```text
HKLM\Software\Classes\CLSID\{CLSID}\InProcServer32
```

The source is subsequently loaded by Windows Camera Frame Server, which is why HKCU-only COM registration should not be treated as a supported design. [Microsoft Virtual Camera sample](https://github.com/microsoft/Windows-Camera/blob/master/Samples/VirtualCamera/README.md)

There is no kernel driver and no Windows driver-signing requirement here. The COM DLL can be an unsigned normal PE unless local WDAC/AppLocker/Smart App Control policy blocks unsigned user-mode code. Authenticode would reduce warnings for distribution but is not the technical gate.

The significant engineering cost is elsewhere:

- Implement a correct `IMFMediaSource`/`IMFMediaStream`.
- Advertise stable media types and timestamps.
- Supply samples without blocking Frame Server.
- Bridge frames from the interactive receiver process into the source DLL, because Frame Server loads it in a service context rather than inside SuperClone’s UI.

Recommended bridge:

- Receiver decodes into D3D11 NV12 textures.
- Publish a small ring of textures using shared NT handles with ACLs permitting Frame Server’s Local Service account.
- Simpler fallback: an NV12 shared-memory ring. At 1080p30 it copies roughly 93 MB/s, acceptable on this PC but less elegant.
- The source always returns the newest complete frame; never build a latency-increasing FIFO.
- When disconnected, return a black “Tablet disconnected” frame rather than hanging `RequestSample`.
- Initially expose fixed `1280×720@30 NV12` and `1920×1080@30 NV12`; add YUY2 if a target legacy client requires it. Microsoft recommends YUY2 for legacy compatibility in camera sources. [Frame Server Custom Media Source guidance](https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/frame-server-custom-media-source)

Before committing, run a synthetic-frame spike and enumerate it in the exact installed versions of Zoom, Teams, OBS, the Windows Camera app, and a browser. API-level confidence is high; application-specific enumeration is a required compatibility test.

### Legacy DirectShow filter

The mechanism is an in-process `IBaseFilter` registered through `IFilterMapper2::RegisterFilter` in `CLSID_VideoInputDeviceCategory`. It is a COM DLL, not a driver; therefore kernel driver signing is not required. A conventional installation uses elevated `regsvr32`/MSI registration. Supporting both 32-bit and 64-bit consumers requires both filter builds and registry views—OBS still ships both for its own virtual camera.

DirectShow is explicitly legacy on Windows 11. Modern Media Foundation/WinRT clients may not enumerate a pure DirectShow source consistently, and loading the filter into each consumer process increases crash and compatibility risk. [Microsoft DirectShow filter categories](https://learn.microsoft.com/en-us/windows/win32/directshow/filter-categories), [DirectShow filter registration](https://learn.microsoft.com/en-us/windows/win32/directshow/implementing-dllregisterserver)

I found no authoritative current guarantee that a per-user DirectShow capture-filter registration will be honored consistently by all modern camera consumers. Treat per-user registration as unsupported, not as a product plan.

### Kernel/UMDF/AVStream camera driver

Reject this route.

A traditional AVStream camera is a kernel-mode minidriver. The older Frame Server custom-source route also requires a PnP stub driver—UMDF, KMDF, or WDM—and Microsoft says that package requires WHQL certification. Modern x64 Windows will not normally load newly produced unsigned drivers; production signing through Microsoft requires a Hardware Dashboard account and certificate. [Microsoft driver-signing requirements](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/code-signing-reqs)

Omar’s machine can run test-signed code because the existing IddCx display driver already does, but that only makes a development experiment possible. It does not make a redistributable camera product, and this route offers no advantage over `MFCreateVirtualCamera`.

### OBS as the host

The lowest-risk Feature A path is:

1. SuperClone displays the incoming camera in its own D3D window.
2. Install OBS.
3. Add SuperClone as a Window Capture source.
4. Set the canvas/output to 1920×1080 at 30 fps.
5. Press **Start Virtual Camera**.
6. Select **OBS Virtual Camera** in Zoom/Teams.

OBS documents that its virtual camera exposes a scene or source to applications such as Zoom and Skype. Its Windows component is installed once with administrator privileges. [OBS Virtual Camera guide](https://obsproject.com/kb/virtual-camera-guide), [OBS Windows installation details](https://obsproject.com/kb/virtual-camera-troubleshooting)

User cost: OBS must be installed and running, the source configured once, and Virtual Camera started for each session. It also adds one capture/composition stage.

A later improvement would be an unsigned OBS input plugin receiving D3D shared textures, avoiding Window Capture and permitting a hidden receiver. That still leaves OBS as a dependency and introduces OBS plugin-version maintenance.

### Plain application window

For Feature B, this is enough:

- View the tablet screen.
- Record it in SuperClone or OBS.
- Share that specific window through Teams/Zoom screen sharing.
- Capture it using OBS and then use OBS Virtual Camera if necessary.

It does **not** create a system camera, so applications that only accept webcam devices cannot select it directly.

### Other real options

- **NDI:** NDI Webcam Input turns any NDI source into a conferencing camera, but Omar would need NDI Tools plus an Android NDI sender or an SDK integration. It replaces one external dependency with another and is unnecessary here. [NDI Webcam Input](https://docs.ndi.video/all/using-ndi/ndi-tools/ndi-tools-for-windows/webcam-input)
- **WebRTC/local browser:** viable for displaying the reverse stream or feeding an OBS Browser Source. A received WebRTC track does not become a Windows camera device; Zoom/Teams would still need window sharing or OBS. WebRTC also adds jitter-buffer and signaling complexity that the measured local TCP architecture does not currently need.
- **UVC gadget:** Android’s official “device as webcam” support starts with Android 14 and requires OEM kernel/Gadget HAL integration. The MatePad is API 31 and vendor-locked. Implementing it would require kernel config, ConfigFS, USB Gadget HAL, vendor init/SELinux work and could conflict with ADB’s USB function. [AOSP device-as-webcam architecture](https://source.android.com/docs/core/camera/webcam), [Linux UVC Gadget requirements](https://cdn.kernel.org/doc/html/latest/usb/gadget_uvc.html)

## 2. Android camera capture

### Lowest-copy path

Use Camera2 directly:

```text
CameraDevice
  → CameraCaptureSession
  → MediaCodec.createInputSurface()
  → hardware AVC encoder
```

Concrete setup:

1. Enumerate with `CameraManager` and `CameraCharacteristics`.
2. Query `SCALER_STREAM_CONFIGURATION_MAP.getOutputSizes(MediaCodec::class.java)`.
3. Create `MediaFormat("video/avc", width, height)` with:

   - `KEY_COLOR_FORMAT = COLOR_FormatSurface`
   - `KEY_FRAME_RATE = 30`
   - `KEY_BIT_RATE = 6–10 Mbit/s` at 1080p
   - `KEY_I_FRAME_INTERVAL = 1`
   - `KEY_MAX_B_FRAMES = 0`
   - `KEY_PRIORITY = 0`
   - probe `KEY_LATENCY`; do not assume Huawei’s codec honors it

4. Configure the encoder and call `createInputSurface()`.
5. Create a `CameraCaptureSession` containing that surface.
6. Use `CameraDevice.TEMPLATE_RECORD`; add only the encoder surface for the lowest load.
7. Drain `MediaCodec` on its own callback/worker thread. Forward `BUFFER_FLAG_CODEC_CONFIG`, SPS/PPS and IDRs explicitly.

Android documents `MediaCodec.createInputSurface()` as a valid camera target. Such surfaces count as private camera streams, avoiding `ImageReader`, YUV access and application-level color copies. [Camera2 output/session documentation](https://developer.android.com/reference/android/hardware/camera2/CameraDevice), [multiple camera streams](https://developer.android.com/media/camera/camera2/multiple-camera-streams-simultaneously)

CameraX’s `VideoCapture`/`Recorder` is convenient for files but is not the cleanest interface for extracting elementary H.264 access units into this protocol. Camera2 gives direct ownership of the encoder surface and codec output. Add a second `SurfaceView` only if a local camera preview is genuinely needed; it increases camera/HAL and memory load.

### Realistic profile

Start with:

- Camera: 1920×1080, 30 fps, H.264, 6–10 Mbit/s.
- Fallback: 1280×720, 30 fps, 3–5 Mbit/s.
- Do not make 1080p60 or 4K part of the MVP.

The repository does not contain a verified codec-capability dump for this exact MatePad variant. Therefore 1080p30 is a realistic starting target, not a confirmed ceiling.

At runtime, check:

- `VideoCapabilities.areSizeAndRateSupported()`
- `getSupportedPerformancePoints()`
- `CodecCapabilities.getMaxSupportedInstances()`

The last value is only an upper-bound hint; Android explicitly warns that actual concurrent capacity may be lower depending on current resources. [Android codec capabilities](https://developer.android.com/reference/android/media/MediaCodecInfo.VideoCapabilities.html), [concurrent codec instances](https://developer.android.com/reference/android/media/MediaCodecInfo.CodecCapabilities)

### Coexistence with PC→tablet streaming

There is no direct API conflict between:

- the existing AVC decoder rendering PC frames, and
- a new AVC encoder consuming a camera surface.

There are, however, shared hardware, memory-bandwidth, thermal and power constraints. The camera also activates the ISP. Other Android applications normally cannot use the same camera simultaneously, and a higher-priority foreground application may disconnect SuperClone’s `CameraDevice`.

Acceptance must be measured while the existing stream is running:

- existing decoder submit/display latency;
- PC encoder median and p90;
- pen samples/s and worst gap;
- reverse encoder output cadence;
- thermal throttling over at least 15 minutes;
- behavior when the screen turns off or SuperClone moves to the background.

Android 12 displays the system camera-use indicator. If camera streaming must continue while the app is backgrounded, use a foreground service declared as type `camera`, start it while the Activity is visible, and retain the ongoing notification. [Android camera foreground-service rules](https://developer.android.com/develop/background-work/services/fgs/service-types)

## 3. Capturing the tablet screen

The direct path is:

```text
MediaProjectionManager.createScreenCaptureIntent()
  → user consent result
  → foreground service
  → MediaProjection
  → createVirtualDisplay(..., MediaCodec input Surface)
  → H.264 output
```

The app must:

- show the system consent dialog;
- run an ongoing foreground service declared as `mediaProjection`;
- show its foreground-service notification;
- register `MediaProjection.Callback`;
- release the virtual display, surface and codec when `onStop()` arrives.

The current app targets SDK 34 ([build.gradle.kts](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/build.gradle.kts:13>)), so its manifest should include both `FOREGROUND_SERVICE` and `FOREGROUND_SERVICE_MEDIA_PROJECTION`, even though the actual tablet is API 31. [Android MediaProjection flow](https://developer.android.com/reference/android/media/projection/MediaProjectionManager)

On this API-31 tablet, projection is effectively whole-display capture rather than Android 14’s single-app selection. Design every user-initiated start as a new consent session; do not depend on caching/reusing the permission token.

### Foreground behavior and loops

MediaProjection captures whatever is composited onto the tablet display, including SuperClone itself when it is foreground.

A loop occurs only if the cycle is closed:

```text
Windows captured display
 → tablet SuperClone client
 → MediaProjection
 → PC reverse window
 → that same Windows captured display
```

Prevent it through one or more of:

- Keep the reverse-view window on a Windows monitor that the PC→tablet stream is not capturing.
- Pause reverse-screen transmission while the SuperClone client itself is foreground.
- Mark the incoming-PC `SurfaceView` or Activity secure with `SurfaceView.setSecure(true)` or `FLAG_SECURE`, so MediaProjection blanks that surface rather than retransmitting it. Android documents secure surfaces as excluded from screenshots and non-secure displays. [Android secure-surface behavior](https://developer.android.com/reference/android/view/Display)

The secure-surface approach needs an on-device HarmonyOS test because vendor compositing behavior can vary.

### HarmonyOS-specific risks

Confirmed:

- Huawei shows its own “allow this application to record/project your screen” dialog for third-party screen recording.
- Protected/privacy-sensitive applications may appear black or refuse screenshots/recording.
- HarmonyOS provides additional app-launch, background-running and battery-optimization controls that may need manual allowance for long-lived operation. [Huawei projection prompt](https://consumer.huawei.com/cn/support/content/zh-cn16002152/), [Huawei protected-content behavior](https://consumer.huawei.com/cn/support/content/zh-cn00431504/), [Huawei background protection](https://consumer.huawei.com/en/support/content/en-us15850069/)

Still unconfirmed on this particular MatePad:

- Whether Huawei caps MediaProjection encoder cadence below 30 fps.
- Whether it inserts additional compositor buffering.
- Which AVC encoder implementation is selected.
- How aggressively it terminates the foreground service under thermal or battery pressure.
- Exact rotation behavior when the tablet changes orientation.

Treat those as a one-day hardware spike, not architecture assumptions.

## 4. Protocol and connection architecture

### Use a second connection

Do not carry reverse video over the existing session.

The current wire format is reusable, but the existing session implementation is deliberately single-purpose:

- `MSG_VIDEO_FRAME` currently means PC→tablet video ([Protocol.h](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/Protocol.h:21>)).
- The Windows `ReaderLoop` accepts only input, heartbeat and disconnect messages; an upstream video message currently closes the connection as unknown ([Protocol.cpp](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/Protocol.cpp:203>)).
- Android has one bounded writer queue for input and control and one writer thread. Adding encoded AUs would place pen events behind video bytes ([ProtocolSession.kt](</C:/New folder (3)/hostinger/Screen clone/AndroidClient/app/src/main/java/com/superclone/client/protocol/ProtocolSession.kt:34>)).
- Windows `ConnectionManager` explicitly owns only one active session and new sessions can replace it ([ConnectionManager.h](</C:/New folder (3)/hostinger/Screen clone/WindowsServer/Connection/ConnectionManager.h:13>)).

TCP is full duplex, so PC→tablet and tablet→PC have separate TCP flow control. The problem is not automatically cross-direction TCP head-of-line blocking; it is application-level serialization of tablet video with pen/control messages, shared lifecycle, and the inability to preempt a large IDR once writing begins.

Recommended design:

- Add `UplinkConnectionManager` and `UplinkProtocolSession`.
- Use separate USB/Wi-Fi ports, for example 8082/8083.
- Add a second ADB reverse mapping for the USB port.
- Retain the existing 10-byte frame header and `TCP_NODELAY`.
- Give the uplink its own handshake, heartbeat, reconnection and source state.
- New messages:

```text
UPLINK_HELLO            source, codec, dimensions, fps, session nonce
UPLINK_HELLO_ACK        accepted format and limits
UPLINK_VIDEO_CONFIG     SPS/PPS plus stream generation
UPLINK_VIDEO_AU         encoded access unit and source PTS
UPLINK_REQUEST_IDR
UPLINK_SOURCE_STATE     stopped/camera/screen/error
```

The PC receiver thread should only validate and enqueue compressed AUs. It must never decode inside the socket reader.

On the tablet, use a dedicated codec-drain worker and dedicated socket writer. Keep at most roughly one or two frames of compressed data queued. If congestion makes the queue unsafe, discard until the next IDR and request a sync frame; do not retain seconds of “reliable but late” video.

Future audio should get another stream/socket rather than being mixed into the video queue. scrcpy independently arrived at separate video, audio and control sockets for the same isolation reasons. [scrcpy development architecture](https://github.com/Genymobile/scrcpy/blob/master/doc/develop.md)

### Bandwidth

The existing path uses approximately 42 Mbit/s, while the measured link has substantially more raw capacity ([HANDOVER.md](</C:/New folder (3)/hostinger/Screen clone/docs/HANDOVER.md:262>)).

Expected combined load:

- existing path: ~42 Mbit/s;
- reverse camera 1080p30: 6–10 Mbit/s;
- reverse screen 1600×1040@30: about 6–10 Mbit/s;
- control/pen: negligible.

Only one reverse source should run at a time. A ~50–55 Mbit/s total target is plausible on the measured 5 GHz connection, but ADB’s tunnel—not USB signaling—is already known to be the cable constraint. Measure both transports again with simultaneous traffic.

## 5. PC decode

Use the Windows Media Foundation H.264 decoder MFT directly.

Recommended sequence:

1. Enumerate through `MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, …)` with hardware, async/sync, and sort/filter flags.
2. Configure input as `MFVideoFormat_H264_ES`.
3. Provide frame dimensions, rate, progressive interlace mode and pixel aspect ratio.
4. Feed Annex-B access units with start codes. Send SPS/PPS before the first IDR and after every encoder reconfiguration.
5. Set sample time/duration from the Android source timestamp.
6. Set `CODECAPI_AVLowLatencyMode=1`; Microsoft’s H.264 decoder unusually expects `VT_UI4` for this property.
7. Create an `IMFDXGIDeviceManager`, send `MFT_MESSAGE_SET_D3D_MANAGER`, and negotiate NV12 D3D11 output surfaces.
8. Render those textures through the existing D3D11 infrastructure to a swapchain/window.

Microsoft’s inbox decoder accepts Baseline/Main/High H.264, Annex-B input and NV12 output, and can use DXVA hardware acceleration. [H.264 decoder requirements](https://learn.microsoft.com/en-us/windows/win32/medfound/h-264-video-decoder), [D3D11 decoding in Media Foundation](https://learn.microsoft.com/en-us/windows/win32/medfound/supporting-direct3d-11-video-decoding-in-media-foundation)

A Source Reader is not simpler for the current raw access-unit protocol: it wants a byte-stream handler or media source around the elementary stream. Direct MFT feeding matches the existing encoder style and avoids an unnecessary custom parser layer.

FFmpeg with D3D11VA is a defensible prototype alternative, but it adds deployment/licensing/version surface and does not remove the eventual Media Foundation virtual-camera work.

### Latency and contention

Expected, but not yet measured on this PC:

- hardware H.264 decode itself: approximately 1–4 ms at 720p30/1080p30;
- D3D presentation: 0–16.7 ms depending on vsync phase;
- total camera-to-PC display: more likely 60–120 ms once sensor exposure, camera HAL, Android encode and presentation are included.

The Intel HD 530 has fixed-function H.264 encode/decode support, so simultaneous encode and decode are plausible. It is not safe to assume they are free: they share the Intel media engine, memory bandwidth, power and clocks. [Intel Quick Sync support](https://www.intel.com/content/www/us/en/support/articles/000037112/graphics.html)

Acceptance gate: the existing PC→tablet encoder must remain at its current cadence and latency distribution while reverse decode is active. If encoder p90 or pen worst-gap regresses, reduce reverse resolution/bitrate/fps before considering software decode.

Do not introduce HEVC here. The repository has already measured it slower on this silicon, and the current Android HEVC configuration path remains unfinished.

## 6. Sequencing and honesty

### First, run a zero-code bake-off

Current scrcpy already supports:

- Android screen mirroring on Windows;
- Android 12+ camera mirroring;
- H.264 hardware encoding;
- recording;
- 30–120 fps where the device supports it;
- approximately 35–70 ms claimed latency;
- no root and no persistent Android installation.

It does **not** expose a Windows camera on Windows; its V4L2 webcam output is Linux-only. But its window can be sent through OBS Virtual Camera. [Official scrcpy project](https://github.com/Genymobile/scrcpy), [scrcpy camera mode](https://github.com/Genymobile/scrcpy/blob/master/doc/camera.md)

Test:

```powershell
scrcpy --video-source=camera --camera-facing=front --camera-size=1920x1080 --camera-fps=30 --no-audio --print-fps
scrcpy --max-size=1600 --max-fps=30 --no-audio --print-fps
```

If scrcpy + OBS is operationally acceptable, building Feature B is not a good use of Omar’s time. It already solves the problem with a more mature implementation. Feature A is worth building only if the desired value is one-click SuperClone integration, native camera enumeration, or coexistence controls tailored to the existing display product.

### If building, use this order

1. **Shared infrastructure spike:** second socket, H.264 receiver, MF decoder and plain PC window. MediaProjection can be used as the temporary source because it quickly exercises the complete path.
2. **Feature A product MVP:** Camera2→MediaCodec, front/back selection, 1080p30 with 720p fallback, PC window, OBS instructions. Camera is the first real product feature because it provides more unique value; scrcpy already handles Feature B.
3. **Feature B MVP:** 1600×1040 or capability-aligned equivalent at 30 fps, whole-display consent, orientation handling, secure-content/loop guard, PC window and optional encoded recording.
4. **Native virtual camera:** synthetic-source validation, custom MF media source, IPC bridge, then real frames.
5. Only afterward consider OBS plugins, audio, 60 fps, multiple simultaneous reverse sources or automatic background startup.

### Smallest genuinely useful versions

**Feature A**

- Front/back camera selector.
- 1080p30 AVC; 720p30 fallback.
- No audio initially.
- PC preview with reconnect and rotation.
- OBS Window Capture recipe.
- Camera/privacy indicators and explicit stop action.

This is already useful as a webcam workflow even before native enumeration.

**Feature B**

- Whole-tablet screen at approximately 1600×1040, 30 fps.
- Consent and foreground notification handled correctly.
- Landscape/portrait reconfiguration.
- Plain PC window.
- Window sharing plus optional direct H.264-to-MP4 recording.
- No remote control or audio initially.

### Final honesty

Neither feature is inherently a bad idea at 720p30 or 1080p30. Running native-resolution 2456×1600 at 60 fps in both directions while also driving OBS or a virtual-camera conversion chain would be a bad target on this hardware and contrary to the product’s real priority: preserving drawing latency.

The native Windows virtual camera is viable without buying a certificate. The uncertain parts are engineering and on-device behavior, not signing:

- actual concurrent codec capacity and thermals on this exact MatePad;
- HarmonyOS MediaProjection/frame-pacing behavior;
- MF virtual-camera enumeration in Omar’s exact conferencing applications;
- resource contention between HD 530 decode and the existing measured encoder;
- Frame Server IPC permissions and texture-sharing behavior.

Those four checks should be proven by focused spikes before any large implementation.