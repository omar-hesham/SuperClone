# Research brief: full audit + decision document for SuperClone reverse & control

You are auditing and advising, NOT writing code. Do not modify the repo. Produce a written,
structured analysis. Read: docs/HANDOVER.md, docs/plans/2026-08-27-reverse-screen.md,
docs/plans/2026-08-28-pending.md, and the reverse/control code under WindowsServer/ (ReverseVideoSink,
ReverseVideoReceiver, ReverseRenderer, ControlChannel, Protocol, Main, AppUi, Connection/*) and
AndroidClient (ReverseCapture, ReverseCaptureService, MainActivity, protocol/*, connection/*),
plus ControlAgent/.

## Context: what the system does now (branch reverse-foundation)
PC<->tablet. Forward (PC screen -> Huawei MatePad, pen back) is the shipped product. This session
added the REVERSE direction and PC-side CONTROL:
- Tablet screen mirrored to a PC window (H.264, hardware-decoded on the PC's Intel Gen9 now that
  forward encode is paused during mirroring), "Mirroring tablet" dashboard stats, direction
  selector (PC->Tablet / Tablet->PC over MSG_MIRROR_REQUEST/STATUS on the forward session).
- "Pure Tablet->PC" mode: forward video paused, tablet activity backgrounds so its own screen is
  mirrored; forward session kept alive for control/status.
- PC-side tablet control (scrcpy-style): a shell-uid app_process injection agent launched over adb,
  driven by a socket the PC reaches via adb forward; mouse works end-to-end in LANDSCAPE; keyboard
  (English/keycodes) works; rotation tracked via a display-size poller.

## MEASURED HARDWARE FACTS (do not contradict; ground recommendations in these)
- PC: Windows 10 19045, Intel HD 530 (Gen9). NVIDIA disabled and must stay disabled.
- Tablet: HarmonyOS/Android 12 (API 31). Probed encoders (MediaCodecList.ALL_CODECS): ONLY software
  AVC encoders (c2.android.avc.encoder, OMX.google.h264.encoder). NO hardware encoder exposed, NO
  HEVC encoder at all. At 1920x1080: areSizeAndRateSupported(60)=false, (30)=true, achievable
  ~36..52 fps. 1920x1200 and 2456x1600 unsupported by these software encoders. 1280x800@60 works.
- com.android.shell has INJECT_EVENTS granted; app_process injection works; agent injection is 1:1
  in the display's current coordinate space in BOTH orientations.
- Reverse control transport is adb (USB) today; Wi-Fi has no adb path for control.
- Known open issues: portrait control mapping is off because the reverse VirtualDisplay is a fixed
  1280x800 that pillarboxes portrait content; Arabic/Unicode keyboard is skipped (needs a
  clipboard/IME path); occasional reverse frame-drop bursts.

## Produce these four sections

### 1. Inventory: done / missing / bugs
A precise table of every reverse+control feature: state (done/partial/missing), and every KNOWN or
LIKELY bug or fragility you find in the code (cite file:line). Include the flaky manual-test
failure modes (consent races, orphaned agents, state desync) and whether the CODE or the test
method caused them.

### 2. Open decisions (recommend, with the real tradeoff)
For each, give a recommendation grounded in the measured facts:
- Mirror quality profiles (FHD30 / FHD-max~48-52 / 720p60) - is the 3-way selector the right model?
  any better default?
- Portrait control - is recreating the VirtualDisplay at the rotated size the right fix, or map
  around the pillarbox? cost/benefit.
- Arabic/Unicode keyboard - clipboard-paste via the tablet app vs an IME vs KeyCharacterMap; the
  cleanest reliable route on this locked device.
- Full HD @ true 60 - is it genuinely impossible given software-only encoders, or is there ANY
  legitimate route (different color format, a vendor codec name we missed, lowering to a size the
  encoder rates at 60)? Say clearly if it's a hard wall.
- Control over Wi-Fi (no adb) - accessibility-service fallback: worth it or not?

### 3. Best practices - stop the error-prone iteration
We have been building by trial-and-error: dispatch a change, build, poke-test on the device by
hand, discover a bug, repeat. Recommend a workflow that catches these BEFORE the device: what
automated checks, what invariants to assert, what to log, and how to structure the on-demand
smoke-test harness Omar wants (triggerable from the PC dashboard AND the tablet, exercises every
path, aggregates all errors into one log, and PAUSES to ask the human for physical steps like
"tap Allow" / "rotate the tablet" / "plug the cable" then verifies the resulting state). Design it
concretely.

### 4. Performance & stability
The reverse mirror shows occasional frame-drop bursts and the software encoder is the ceiling.
Analyze: where the remaining drops come from (queue depth, USB burst arrival, worker loop), PC
CPU/GPU/RAM cost of SuperCloneServer.exe per scenario and how to measure it, and connection
stability (the consent/backgrounding/teardown interactions). Rank fixes by value/effort.

Rank everything by value vs effort/risk. Mark inference vs confirmed. English, dense, structured.
This becomes the single decision document Omar reads to choose what to do next.
