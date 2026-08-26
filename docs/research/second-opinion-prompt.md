# Prompt for a second opinion

Copy everything below the line into another AI. It is self-contained — it
assumes no access to the repository.

---

I need a technical second opinion on a feature design. Be blunt, name real APIs,
and say clearly what will not work. Flag anything you are inferring rather than
confirming.

## What exists today, and works

I built a program called SuperClone. It turns my Huawei MatePad 11.5 tablet into
a **third display and pen tablet** for my PC, so I can draw in Adobe Fresco on
the tablet while Fresco runs on the PC.

It is finished and measured:

- Windows side: our own IddCx virtual display driver (test-signed) creates a
  third monitor. DXGI Desktop Duplication captures it, a D3D11 video processor
  converts BGRA to NV12, Intel Quick Sync encodes H.264, and a typed TCP
  protocol sends it.
- Two transports: USB via an `adb reverse` tunnel, and direct Wi-Fi on a LAN
  socket. Both measured; Wi-Fi is equal or slightly better, because adb's tunnel
  is the constraint rather than USB.
- Android side: MediaCodec decodes to a SurfaceView, with local ink drawn
  through `androidx.graphics` `CanvasFrontBufferedRenderer` plus motion
  prediction, so the stroke appears under the pen instantly.
- Pen goes back to the PC and is injected with `InjectSyntheticPointerInput`
  using PT_PEN with real pressure.

Measured costs: pen samples 240/s, capture 60/s, encode 2–3ms, send 0.28ms,
tablet decode-to-surface 7–10ms, roughly 40ms end to end. Capture, encode and
transport together are about 3ms of that — the rest is two 60Hz vsync waits and
the drawing app itself.

## What I want to add

The same program, the same dashboard, but working in **both** directions. Four
modes I can choose between:

1. **PC screen on the tablet** — exists, works.
2. **Tablet's Android screen shown on the PC** — new.
3. **Tablet front camera as a camera device on the PC** — new.
4. **Tablet back camera, same** — new.

For the cameras I specifically want Windows to see a **real camera device**, so
Zoom, Teams, OBS or anything else can select it — not just a window inside my
own program.

Modes 2, 3 and 4 are the same pipeline with different sources, so I expect to
build one reverse path and switch what feeds it.

## Hard constraints — please respect these, they are measured facts

- **The PC runs Windows 10 Pro, build 19045.** Not Windows 11. This matters:
  `MFCreateVirtualCamera` requires Windows 11 build 22000 or later, so that API
  is unavailable to me. Two prior consultants recommended it as the primary
  route before this was checked.
- **GPU: Intel HD 530 (Skylake, Gen9)**, doing all encode and decode. An NVIDIA
  Quadro P3000 exists in the machine but is **disabled and must stay disabled** —
  enabling it makes `DuplicateOutput` return `DXGI_ERROR_UNSUPPORTED` from every
  adapter including Intel, which kills screen capture entirely.
- **Tablet: HarmonyOS on an Android 12 base (API 31)**, 2456x1600, vendor-locked
  to 60Hz. `Surface.setFrameRate(120)` executes without error and is ignored.
- **No paid certificates.** I cannot sign a driver. Anything requiring EV code
  signing or WHQL is out.
- The existing PC→tablet drawing path is the product and must not regress. The
  forward stream already uses about 42 Mbit/s.

## What two previous consultants already agreed on

Both, independently:

- A kernel or UMDF camera driver is dead without signing.
- An Android UVC gadget is dead on this locked tablet.
- Android camera path should be `Camera2` straight into
  `MediaCodec.createInputSurface()` — no `ImageReader`, no CPU copy.
- `MediaProjection` on API 31 costs a consent dialog **every session**, a
  foreground service with `foregroundServiceType="mediaProjection"`, and a
  persistent notification. None avoidable at this API level.
- PC decode should be the Media Foundation H.264 decoder on the existing D3D11
  device; decode and encode are separate fixed-function blocks on Gen9 so they
  should not contend.
- Target 720p30 first, then try 1080p30. Not 60fps, not native resolution.
- Build the screen mode first, because it proves the whole reverse pipeline with
  no Windows integration risk, then swap in the camera source.
- **scrcpy already does both of these for free** — screen and, since Android 12,
  camera — but only as a window on Windows, not as a camera device.

They **disagreed** on one thing: whether reverse video should ride the existing
TCP session as new message types (reusing heartbeat, reconnect and transport
selection) or use a dedicated second connection.

## What I actually want from you

1. **Given Windows 10, how do I get a real camera device that Zoom and Teams
   will enumerate?** Is an unsigned DirectShow source filter still enumerated by
   current Zoom, Teams and Chrome on Windows 10, or have they moved to Media
   Foundation only? Is OBS's virtual camera a reasonable permanent answer or
   only a stopgap? Is there any route I have not considered?
2. **Settle the protocol disagreement**: one session with new message types, or
   a separate connection? Give the reason, not just the choice.
3. **Is upgrading to Windows 11 the right move here**, purely to unlock
   `MFCreateVirtualCamera`? What would I gain and what would I risk, given the
   virtual display driver and the disabled GPU situation above?
4. **Is any of this worth building at all**, given scrcpy exists? Be honest. I
   value having one program and one dashboard, but not at any cost.
5. Anything the previous two consultants missed.

Rank your recommendations by value versus effort and risk. Where you are
guessing, say so.
