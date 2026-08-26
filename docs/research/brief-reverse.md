# Research brief: reverse-direction video — tablet camera and tablet screen into Windows

You are researching and designing, not implementing. Do not modify the
repository. Produce a written technical answer.

## The existing system (read it — it is at the `--cd` path)

SuperClone streams a Windows PC's screen to a Huawei MatePad 11.5 and injects
pen input back. That direction is finished and measured: DXGI capture → Intel
Quick Sync H.264 → typed TCP over adb-reverse USB or direct Wi-Fi → MediaCodec
on the tablet. Roughly 3ms of PC-side pipeline in a ~40ms end-to-end path.

Read `docs/HANDOVER.md` first. It carries the hardware constraints and a list of
things already settled by measurement — do not re-propose those.

## What is wanted now — two NEW features, both in the OPPOSITE direction

**Feature A — the tablet's camera as a Windows webcam.**
Omar opens the camera on the tablet; Windows sees a normal video capture device.
He can then pick it in Zoom, OBS, Teams, or record from it. The tablet becomes a
wireless webcam.

**Feature B — the tablet's own Android screen shown on the PC.**
Not the current direction. The tablet's screen — Android itself, its apps — is
displayed in a window on the PC, and ideally is also available as a capture
device so it can be recorded or shared.

Both are the same pipeline with different sources (camera vs screen) and both
need somewhere for the frames to land on Windows. Treat them together.

## Fixed constraints

- **PC:** Dell Precision 7720, Intel HD 530 (Skylake Gen9). The NVIDIA Quadro
  P3000 is disabled and MUST stay disabled — enabling it breaks DXGI capture
  from every adapter. Intel-only for encode and decode.
- **Tablet:** MatePad 11.5, HarmonyOS on an Android 12 base (API 31), 2456x1600,
  vendor-locked to 60Hz.
- **Link:** USB via adb reverse, and 5GHz Wi-Fi. Both already implemented and
  measured; Wi-Fi is equal or slightly better because adb's tunnel is the
  constraint, not USB.
- **No paid services, no new hardware.** The existing IddCx virtual display
  driver is test-signed only; Omar's budget for certificates is currently zero.
- Everything must coexist with the existing PC→tablet path, which must not
  regress. It is the product; these are additions.

## Questions

### 1. The Windows side — where do frames land so other apps can see them?

This is the crux. Rank the real options and be specific about what each costs
**given that we cannot buy a code-signing certificate right now**:

- A **virtual camera** that Zoom/OBS/Teams enumerate. What are the actual
  mechanisms on Windows 11 in 2026 — Media Foundation Virtual Camera
  (`MFCreateVirtualCamera`), a legacy DirectShow filter, a kernel/UMDF camera
  driver? Which of these need signing, which need registration, which work
  unsigned or per-user? Name the API and its requirements precisely.
- **OBS virtual camera as a host** — can we feed OBS instead of writing a
  camera? What would that cost the user in setup?
- A **plain window in our own app** (no system camera device) for Feature B. Far
  cheaper; say clearly what it gives up.
- Anything else real: NDI, WebRTC to a local page, a UVC gadget.

Say explicitly which options are dead without a signed driver and which are not.

### 2. The Android side — getting the camera out

`CameraX` / `Camera2` → encoder → network. Concretely: which surface path gets
frames into `MediaCodec` with least copying, what resolution and frame rate is
realistic to encode on this SoC while the existing display client may also be
running, and does running the camera conflict with the existing pipeline?

### 3. The Android side — capturing the tablet's own screen

`MediaProjection` is the obvious route. What does it cost the user (the consent
dialog, a foreground service, a persistent notification)? Can it capture while
our own app is foreground, or does that produce a feedback loop when the PC also
displays it? Are there HarmonyOS-specific traps?

### 4. Protocol and architecture

The current protocol is one TCP session, PC→tablet video plus tablet→PC input.
These features add tablet→PC video. Should that be the same session with new
message types, a second connection, or something else? What does the existing
`ProtocolSession` / `ConnectionManager` design make easy or hard? Consider
bandwidth: the existing path already uses ~42 Mbit/s.

### 5. Decode on the PC

Frames now arrive at the PC. Intel Quick Sync H.264 **decode** via Media
Foundation, or something simpler? What is the realistic latency, and does
decoding compete with the encoder already running for the display path?

### 6. Sequencing and honesty

Which feature should be built first and why? What is the smallest version of
each that is genuinely useful? And say plainly if either is a bad idea on this
hardware, or if an existing free tool already does it well enough that building
it is not worth Omar's time.

## What a good answer looks like

- **Name real APIs, classes, and requirements.** "Use a virtual camera" is
  useless; "`MFCreateVirtualCamera` requires the source to be a packaged
  MSIX-registered app and the DLL to be signed" is useful — verify claims like
  that rather than asserting them.
- **Rank by (value to Omar) / (effort and risk)**, given no certificate budget.
- **Say what will not work and why.** Rejections are as valuable as proposals.
- **Flag confidence.** Mark what you are inferring versus confirming, so it can
  be verified before it costs a day.

Answer in English. Structure it. Density over length.
