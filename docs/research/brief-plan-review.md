# Review brief: critique a build plan for the reverse-direction features

You are reviewing a plan, not writing one. Be adversarial. Your job is to find
what is wrong, missing, or mis-sequenced. Praise only what survives scrutiny.

Read `docs/HANDOVER.md` for the system, and
`docs/research/findings-reverse-x.md` and `docs/research/findings-reverse-codex.md`
for the two prior research answers this plan is responding to.

## Critical correction those two answers did not have

Both prior consultants recommended `MFCreateVirtualCamera` as the primary route.
**That API requires Windows 11 build 22000. This machine is Windows 10 Pro build
19045** — verified by running the check, after the brief they were given wrongly
said "Windows 11". So MF virtual camera is unavailable, and DirectShow or OBS are
the live options. Keep that in mind while reviewing.

## The plan under review

A four-mode bidirectional program: PC screen to tablet (exists), tablet screen
to PC, tablet front camera and back camera to PC as a **real Windows camera
device** that Zoom/Teams/OBS can select.

**Governing principles:** measure before and after every phase with a numeric
acceptance gate; zero edits to the forward drawing path (`Encoder.cpp`,
`InputInjector`, forward pacing); one change per commit, revertible; no audio
(virtual audio endpoint needs signing — out of scope, documented).

**Architecture:**

- Tablet: a foreground `ReverseService` with `mediaProjection` type. A source
  abstraction with two implementations — `ScreenSource` (MediaProjection +
  VirtualDisplay) and `CameraSource` (Camera2 + `createInputSurface()`, front and
  back mutually exclusive). Both present one Surface to a single MediaCodec
  H.264 encoder, 720p30 at 6 Mbit/s by default.
- Transport: a **second socket accepted by the same existing listeners** (8080
  USB / 8081 Wi-Fi), distinguished by a new `role` byte in HELLO. Stated
  rationale: fault isolation from the forward product path, while adding zero
  new firewall surface.
- PC: `ConnectionManager` accepts `role=REVERSE` as a second concurrent session;
  Media Foundation H.264 decoder MFT on the **existing D3D11 device** (decode and
  encode are separate blocks on Gen9). Then either a standalone swapchain window
  (screen mode), or `VideoProcessorBlt` NV12→BGRA on GPU → staging → Map → a
  named shared-memory ring `SuperCloneCam`, read by a **vendored open-source
  DirectShow filter** (softcam or UnityCapture, both MIT), built x64+x86 and
  registered with `regsvr32` from the launcher's existing elevation path.

**Phases and exit gates:**

- **R0** — protocol scaffolding: `ROLE_REVERSE`, messages `REV_START{w,h,fps,bitrate}`,
  `REV_FRAME`, `REV_STOP`, `REV_SET_BITRATE`, `REV_REQUEST_IDR`; second concurrent
  session with its own heartbeat; dashboard radio Off/Screen/Front/Back persisted
  to `settings.ini`; `[rev]` log lines. **Gate:** two concurrent sessions stable
  for 10 minutes with active drawing on the forward path, zero regression in
  forward metrics. *Estimate 1–2 days.*
- **R1** — screen mode end to end, standalone resizable window, 1280×800 or
  720p, 30fps, 6 Mbit/s, GOP 2s, `KEY_LOW_LATENCY=1`. **Gate:** perceived
  glass-to-glass ≤150ms, 30fps sustained in ≥95% of measurement windows, no
  measurable effect on concurrent drawing. *Estimate 3–5 days.*
- **R2** — swap in the camera source behind a `ReverseSource` interface.
  **Gate:** same as R1 with the camera. *Estimate 2–3 days.*
- **R3** — the DirectShow filter and shared-memory ring; **mandatory
  compatibility matrix**: Zoom desktop, new Teams, current Chrome, OBS, with the
  Windows Camera settings page expected to *not* show it (documented as
  expected). **Gate:** camera enumerates and delivers in at least Zoom + Chrome,
  ≤200ms, no corruption after 10 minutes. *Estimate 4–6 days.*
- **R4** — adaptive reverse bitrate via `REV_SET_BITRATE` driven by PC queue
  depth; automatic forward downgrade to Viewing mode while reverse is active;
  handover and compatibility-matrix documentation; new tag. *Estimate 2 days.*

**Risk register (abbreviated):** future Chrome dropping DirectShow (low now,
matrix detects it, Win11 vcam is the deferred alternative and the ring stays
constant between them); group policy wiping the filter registration the way it
wiped our firewall rules (launcher re-registers if the CLSID is missing);
simultaneous reverse encode plus forward decode raising tablet temperature
(720p30 default plus thermal monitoring); adb contention with scrcpy
(documented only); tunnel budget 42 Mbit forward plus 6–8 reverse (Wi-Fi first
for reverse, automatic forward reduction).

**Total estimate: 12–18 days.**

## What I want from you

1. **Sequencing.** The plan validates its riskiest assumption — that an unsigned
   DirectShow filter is enumerated and delivers frames in current Zoom, Teams and
   Chrome **on Windows 10** — in R3, after roughly ten days of work. Is that the
   right order? What would you do instead, and what exactly would the earlier
   test consist of?
2. **The DirectShow question itself.** Do current Zoom desktop, new Teams and
   current Chrome still enumerate DirectShow capture sources on Windows 10, or
   have they moved to Media Foundation only? This is the load-bearing assumption
   of the whole camera feature — verify it rather than assuming, and say how
   confident you are.
3. **softcam versus UnityCapture**, or a third option. The plan calls it a
   coin-flip; is it? Consider licence, maintenance, format support, x86+x64,
   and how dumb the reader can actually be.
4. **The second-socket-same-listener design.** It claims fault isolation with
   zero new firewall surface. Does that hold? What breaks when the forward
   session drops, when reverse connects first, or when two tablets connect?
5. **What is missing.** Rotation, tablet audio (declared out of scope — agree?),
   what happens when the user drags the reverse window onto the captured virtual
   display, permission revocation mid-session, HarmonyOS killing the foreground
   service, and anything else the plan does not mention.
6. **Is the estimate honest** at 12–18 days? And given that `scrcpy` already
   does both screen and camera for free — a point the plan never mentions —
   should this be built at all, or only the parts scrcpy cannot do?

Rank your criticisms by how much damage they prevent. Where you are inferring
rather than confirming, say so. Answer in English, dense and structured.
