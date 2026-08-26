# SuperClone — Handover

Current as of 2026-08-26. Written for an agent or developer picking this up
cold, after several sessions of measurement on the real hardware.

---

## 1. What this is

A Windows app plus an Android app that turn Omar's **Huawei MatePad 11.5** into
a **third display and pen tablet** for his Windows 11 PC. The use that matters:
**drawing in Adobe Fresco**. Pen feel and drawing latency are the top quality
metric; video smoothness is secondary and is already acceptable to him.

Omar owns SuperDisplay, spacedesk and Duet, has used them, and they work. His
blocker is that they are paid and his trials expired. **Never suggest "just use
SuperDisplay"** — that has already been litigated.

**Goal: perfect on Omar's own machine.** Productisation is deferred
(`docs/PRODUCTION-PLAN.md`) because the budget is currently zero.

---

## 2. State right now

**It works.** Omar has drawn on it and confirmed. Streaming at ~60fps, pen and
pressure correct, both USB and Wi-Fi paths functional.

| | |
|---|---|
| `main` | `f411269`, tagged **`known-good-2026-08-26`** — a state Omar drew on and confirmed |
| `dev` | current working branch; everything new lands here first |
| Driver in use | 48,696-byte build, `DriverVer` 1.2.0.0 |
| Package | `SuperClone\` — server exe and client APK, both current |
| Tablet | running the packaged APK; source, package and device all agree |

**`main` only moves after Omar has tested.** Section 7 explains why that rule
exists and what it cost to learn.

### Added on dev, 2026-08-26 evening (awaiting Omar's acceptance)

- **Display selection from the tablet.** A selector on the tablet (top-right,
  "Drawing ▾") and the same dropdown in the Windows dashboard choose what the
  tablet shows: the drawing display, Screen 1, or Screen 2. New protocol
  message `MSG_SELECT_DISPLAY` (0x12, one byte, both validators changed
  atomically — old exe + new APK will kill the session, ship together). The
  choice persists as `displayTarget` in settings.ini. Physical screens are
  letterboxed 16:9 inside the panel; pen maps through the video rect and lands
  on whichever screen is shown (four-corner calibrated). Implemented by Codex
  from a brief, reviewed and exercised live: Drawing→1→2→Drawing, encoder
  following 2456x1600@80M ↔ 1920x1080@50M. One unexplained reconnect occurred
  minutes after the first-ever switch, recovered instantly, never recurred.
- **Launcher hardened**: BLOCK-rule-aware firewall self-heal in one elevated
  fire-and-forget child, APK versionCode check before installing, 5s cable
  wait with Wi-Fi fallback, single-instance server reuse.
- **Wire pressure default now truly linear** (MainActivity gamma 0.7→1.0);
  the device override was already 1.0, so feel is unchanged — this de-mines
  fresh installs.
- **The x fork was judged, not merged.** Its reverse-direction R0 stack fails
  review hard (decoder never reaches the displayed texture, reverse frames
  ride the pen queue, no foreground service). Verdicts and salvage list:
  `docs/research/findings-fork-*.md`. Reverse work restarts from the gated
  plan in `findings-plan-review-*.md`, not from that code.

### Operational incident, same evening (no code involved)

Connecting a real external monitor scrambled the display topology: Windows
fell into Duplicate (`1|2`), and the virtual display's mode dropped to
1640x1068 — the tablet then letterboxed a 16:9 stream from a stale server
instance that had also been squatting port 8081 through an inherited adb
socket handle. Fix: Win+P → Extend (Omar), `ChangeDisplaySettingsEx` back to
2456x1600@60 (scripted), `adb kill-server` + server restart to free 8081.
Three foreign virtual-display drivers (spacedesk, SuperDisplay, USB Mobile
Monitor) remain installed and are prime suspects for the scramble; Omar has
not yet decided disable/uninstall/keep.

### Known and accepted

- **A `+` crosshair follows the pointer on the tablet.** It is the Windows
  cursor, not Fresco's — it appears with the mouse too, in Paint and Paint 3D as
  well. Windows bakes it into the virtual display's image because our IddCx
  driver does not declare a cursor plane. Section 6 has the diagnosis and the
  attempt that failed. Annoying, not blocking.
- **60Hz on the tablet is a hard constraint**, chased to the end (section 5).

---

## 3. Run it

**Double-click the SuperClone icon on the desktop.** That is the whole
procedure: the server starts and opens its own window; no console.

```powershell
# same thing, and it waits for the tablet and launches the client too
powershell -ExecutionPolicy Bypass -File "SuperClone\Start SuperClone.ps1"
```

| What | Where |
|---|---|
| Ready-to-run package | `SuperClone\` |
| Desktop shortcut | `%USERPROFILE%\OneDrive\Desktop\SuperClone.lnk` — drives the packaged launcher with `-InstallApp`, so one double-click also refreshes the tablet APK. Regenerate with `tools\CreateDesktopShortcut.ps1`. |
| Saved settings | `%LOCALAPPDATA%\SuperClone\settings.ini` — outside the package on purpose, so `SuperClone\` stays deletable |
| Server source | `WindowsServer\` (VS2022, `SuperCloneServer.sln`) |
| Client source | `AndroidClient\` (`gradlew assembleDebug`) |
| Driver source | `WindowsDriver\` (IddCx UMDF2, test-signed) |
| Rebuild the package | `tools\Package.ps1` |
| Install the driver | `tools\InstallDriver.ps1` |

Server flags: `--display N|auto-virtual`, `--list-displays`, `--list-encoders`,
`--quality sharp|balanced|smooth`, `--encoder auto|qsv|nvenc`, `--codec hevc`,
`--no-usb`, `--console`, `--test-pattern`, `--wifi-port N`.
Environment: `SUPERCLONE_BITRATE` (Mbit/s), `SUPERCLONE_LOWPOWER=1`,
`SUPERCLONE_NO_CURSOR=1`.

The driver needs `-p:SpectreMitigation=false` on the MSBuild command line; the
property is set in the vcxproj but evaluated too late to take effect.

### The window

Default; `--console` restores the terminal, which is what you want while
measuring because every number lands there. It runs on its own thread with its
own message loop and talks to the pipeline only through `StatusBoard.h` — the
capture loop never blocks on the UI and does not know a window exists.

Live options, applied without restarting: **Mode** (Drawing/Viewing, drives the
bitrate), **Quality** (encode scale 1.0/0.75/0.60), **Extend vs Clone** (which
output is captured). Applying reuses the hot-plug teardown in `Main.cpp` rather
than adding a second rebuild path.

### Tuning by drawing, without rebuilding

```bash
adb shell settings put global superclone_pressure_gamma 0.7   # wire curve; Fresco follows
adb shell settings put global superclone_ink_gamma 1.0        # local preview width curve
adb shell settings put global superclone_ink_scale 6.0
adb shell settings put global superclone_predict_ms 30        # prediction lead
adb shell settings put global superclone_max_lead_px 48
adb shell settings put global superclone_ink_decay_ms 70
```

These exist because the correct value for each is a matter of feel, and feel
cannot be settled by rebuilding.

---

## 4. Architecture

```
PC:  DXGI Desktop Duplication  ->  D3D11 VideoProcessor BGRA->NV12
     ->  Intel Quick Sync H.264 (async MFT)  ->  typed TCP framing
     ->  USB (adb reverse tunnel, 127.0.0.1:8080)  or  Wi-Fi (0.0.0.0:8081)

Tablet:  MediaCodec -> SurfaceView
         plus local ink through the display front buffer, with prediction
         pen/touch -> typed input messages -> PC

PC:  InjectSyntheticPointerInput (PT_PEN, real pressure)
```

| File | Why it matters |
|---|---|
| `WindowsServer/CompositionPin.cpp` | Stops Windows blinding Desktop Duplication. Section 5. |
| `WindowsServer/Encoder.cpp` | Async MFT with a real `IMFAsyncCallback`. `--list-encoders` probes what the hardware accepts. |
| `WindowsServer/Main.cpp` | One ~530-line function driving the pipeline. Settings changes reuse its hot-plug teardown. |
| `WindowsServer/StatusBoard.h` | The only channel between pipeline and UI. |
| `WindowsServer/AppUi.cpp` | Window and tray, own thread, own message loop. |
| `WindowsServer/InputInjector.cpp` | Pen injection. **Read the virtual-desktop trap in section 5 before touching it.** |
| `WindowsServer/CursorCompositor.cpp` | Draws the pointer from `GetCursorInfo`; DXGI reports no pointer metadata on this machine. |
| `AndroidClient/.../InkFrontBuffer.kt` | Local ink via `CanvasFrontBufferedRenderer`, with prediction. The low-latency path. |
| `AndroidClient/.../InkOverlay.kt` | Classic-View fallback behind the `LocalInk` interface. |
| `AndroidClient/.../VideoDecoder.kt` | Output drains on a dedicated thread. Section 5. |

### Hardware, which is fixed

Dell Precision 7720, **Intel HD 530 (Skylake Gen9)** doing all encoding via
Quick Sync. An **NVIDIA Quadro P3000 exists but is disabled and must stay
disabled** — enabling it makes `DuplicateOutput` return
`DXGI_ERROR_UNSUPPORTED` from *every* adapter, Intel included, killing capture
entirely. Its NVENC MFT stays registered but fails to activate (0x8000ffff),
which is why the encoder walks a candidate list.

---

## 5. Where the time goes, and what has been settled

| Stage | Cost |
|---|---|
| Pen samples on the wire | 240/s, worst gap 16ms |
| Capture | 60/s, zero timeouts |
| Encode | 2–3ms |
| Send | 0.28ms |
| Tablet, submit to surface | 7–10ms |
| Two vsync waits + scanout | ~25ms, not ours |

**Capture, encode and transport together are about 3ms of a ~40ms path — under
10%.** Two independent research agents computed this budget separately and
agreed. Further work in that region is, in one agent's phrase, optimisation
theatre. The remaining latency is two 60Hz timing domains and Fresco itself.

### Findings that cost hours. Do not re-derive these.

**Independent flip blinds Desktop Duplication.** Once a DirectX app (Fresco,
games, anything with a flip swapchain) is the only thing updating an output,
Windows scans it out directly, DWM stops composing, and `AcquireNextFrame`
returns `WAIT_TIMEOUT` forever. Measured: capture decayed 25 → 43 → 14 → 1.3 →
0 fps while Omar was drawing, so his ink never came back at all. Fixed by
`CompositionPin`, a near-invisible topmost window on the captured output.
**Presence alone is not enough** — a static pin still measured 0/s. It must keep
changing, and its cadence is a hard ceiling on the whole system: `WM_TIMER` at
16ms is coalesced to ~38Hz and capture measured exactly 38/s to match. It now
flips alpha at 125Hz off a high-resolution waitable timer.

**Bitrate is the biggest encode-latency lever, by far.** Identical high-motion
content: 12 Mbit/s → encode **197.97ms**, 3.4 fps. 45 Mbit/s → encode
**3.60ms**, 59.1 fps. A fixed-function encoder is cheap with bits to spend and
pathological when CBR squeezes a high-entropy frame — which is exactly what a
fast brush stroke is. Default is 50 Mbit/s at 1080p, clamped 30–80.

**`InjectSyntheticPointerInput` measures from the VIRTUAL DESKTOP origin, not
the primary monitor.** Identical only while every display sits at a non-negative
coordinate — true for this whole project until the virtual display was dragged
LEFT of the primary. The desktop origin became (-1640, 0) and every injection
landed 1640px away: events arrived at 240/s, coordinates were inside the
captured display, the call returned TRUE, and nothing moved. Subtract
`GetSystemMetrics(SM_XVIRTUALSCREEN/SM_YVIRTUALSCREEN)`. **The diagnostic that
found it** was logging `GetCursorPos()` immediately after each injection: y
matched exactly every time and x was out by precisely 1640, the virtual
display's width. A number that exact is not a timing artifact.

**The decoder must be drained on its own thread.** Draining only after
submitting the next input left every frame sitting in the codec for the rest of
the frame interval: 17.9ms average, 42ms worst, against 1.4ms of actual decode.
A dedicated drain thread took that to 7.4ms / 21ms.

**The local ink is what makes drawing feel instant.** It existed as dead code
for most of this project — in the view tree, with nothing calling
`onDown`/`onMove`/`onUp`. Once wired it drew **white** on Fresco's white canvas,
then faded per-segment so the start of a fast circle vanished while the end was
still being drawn. It now rasterises into aging scratch layers, renders through
`CanvasFrontBufferedRenderer` (which skips Choreographer and SurfaceFlinger's
buffer chain, worth 30–50ms), and predicts ahead of the tip with EMA-smoothed
velocity, snapping back to truth on ACTION_UP. **Cost must stay flat** — two
earlier attempts that replayed geometry per frame choked the UI thread hard
enough to read as a dropped connection.

**Wi-Fi matches or beats the USB cable here.** Same content, 25s each: tablet
received 59.9–60.1 fps on Wi-Fi against 52.2–60.1 on USB, shorter receive queue,
zero dropped frames. The constraint on the cable is **adb's tunnel**, not USB.
Same cause: **`adb install` never completes while the server is streaming
through the same tunnel** — it prints "Performing Streamed Install", hangs, and
silently leaves the old APK running. Stop the server before installing.

**120Hz is blocked by the vendor, chased to the end.** `preferredDisplayModeId`
reaches SurfaceFlinger (`sf: 120`); Huawei's `AGPService FrameRateManager` then
logs `final refresh rate 60`. `Surface.setFrameRate(120f, …,
CHANGE_FRAME_RATE_ALWAYS)` on both surfaces **executes with no exception on API
31** — confirmed by live log capture — and the display stays at 60.00fps across
ten samples while streaming. Accepted and ignored. `peak_refresh_rate` is
already `120.0`, so no settings key is the gate. The mechanism is a per-package
classification: the vendor log carries `currPkgName - <pkg>, type - N,
lcdFps - M`, and this app is always `type = -1` (unclassified) while YouTube is
`type = 8`. **Treat 60Hz as fixed.**

**HEVC is slower on this silicon.** 2.5–5.1ms against H.264's 2.2–2.3ms, tested
with Intel's H265 MFT confirmed active, not a silent fallback. `--codec hevc`
remains for retesting elsewhere; the client decoder side is wired but unfinished
(HEVC needs VPS handling).

**Ask the hardware rather than the documentation.** `--list-encoders` sets each
candidate property on every usable MFT and reports accepted or rejected. On this
Quick Sync H.264: `LowPowerEncoder`, `SliceControlMode`, `SliceControlSize`,
`MaxNumRefFrame`, `MinQP`, `CommonLowLatency` all accepted; `VideoUsage`
rejected. `SUPERCLONE_LOWPOWER=1` selects Intel's fixed-function VDEnc path —
measured median 3.73 → 3.26ms, p90 unchanged. Off by default: real, marginal.

**Two Win32 paint traps this code hit.** A GDI brush created inside a paint
handler leaks one object per paint — 7,200 an hour against a 10,000 limit, so
the window starts failing to draw after about ninety minutes. And a parent
painting its whole client area underneath child controls, without
`WS_CLIPCHILDREN` and without double buffering, is what visible flicker is.

**Dismissed Windows Firewall prompts create permanent BLOCK rules.** Six
accumulated under `supercloneserver` and killed Wi-Fi entirely; block outranks
allow, so an explicit allow rule for 8081 changed nothing. The signature was in
the client log: USB failed with ECONNREFUSED immediately while Wi-Fi timed out
after 3000ms — dropped packets, not a closed port.

**A remembered display index can outlive the monitor it named.** The virtual
display has been `DISPLAY24`, `DISPLAY8` and `DISPLAY16` across reboots. A stale
saved index sent the program into test-pattern mode; it now degrades to
auto-virtual and says so.

**Settled, do not revisit:** oneVPL and Intel Media SDK do not support Gen9 and
are discontinued (though classic Media SDK 1.x *did* support Gen9 — the
rejection was right, the stated reason was not). A three-stage threaded pipeline
was built and measured slower, 43 → 27 fps. `QualityVsSpeed=0` beats 90
(1.84ms vs 2.34ms). Release is no faster than Debug; the work is GPU-bound.
Amyuni's virtual display driver is a dead end without their own installer tool.
USB bandwidth is not a constraint: ~240 Mbit/s available, 42 used.

---

## 6. The cursor crosshair, and the attempt that failed

The `+` that follows the pointer is **the Windows cursor**, established by
elimination: it appears with the mouse as well as the pen, in Paint and Paint 3D
as well as Fresco, and it survived `SUPERCLONE_NO_CURSOR=1`, which disables our
own compositing entirely.

Real displays have a hardware cursor plane. Our IddCx virtual display never
declares one, so Windows composites the pointer **into the desktop image**, and
it arrives baked into every captured frame. Nothing on the server side can
remove it — three separate gating attempts failed for exactly that reason.

The fix is `IddCxMonitorSetupHardwareCursor` in our own driver, declaring a
cursor plane so Windows delivers the pointer on a side channel instead. **It was
implemented and it broke the system**: every pen touch dropped the connection.
Reverted; `main` is clean of it.

If you retry it, do so knowing:

- The code compiled, signed and installed cleanly. The fault was behavioural.
- It went in **alongside two other changes** in the same input path, so which
  one broke things is still unknown. Take them one at a time.
- **Windows silently declines a driver whose `DriverVer` is not strictly
  newer** — it reports success and keeps running the old binary. This hid a
  failed install once already and would have blocked the revert too. Bump the
  version on every driver change, including reverts.
- Test with the pen, not with video.

---

## 7. Branching, and the rule that produced it

`main` holds a state Omar has drawn on and confirmed. **Work happens on `dev` or
a topic branch; `main` moves only after he has tested.** Tag
`known-good-2026-08-26` marks the current such state.

The rule exists because three changes went in together — a GPU readback per
pen-down, cursor suppression in the same path, and a driver-level cursor plane —
and every pen touch then dropped the connection. Reverting all three fixed it
and told us nothing about which one was wrong.

Two things to carry from that:

- **One change at a time in the pen path, tested with the pen before the next.**
  This path is where every regression in this project has landed.
- **Test the thing that actually broke.** A 45-second stability run looked
  perfectly clean and meant nothing, because it watched video while nobody was
  drawing — and drawing was the trigger.

Other branches: `codex/latency` and `experiment/three-stage-pipeline` are old,
unmerged, and kept only as record.

---

## 8. Open work

1. **Fresco's own brush smoothing has never been tested with it disabled.**
   Asked five times, never confirmed. Costs thirty seconds and no code, and on
   the budget in section 5 it is plausibly the largest single item left.
2. **Brush-colour matching.** The local preview draws a generic dark line while
   Fresco draws the user's brush, so the handoff at ~40ms reads as a visible
   correction. The clean design — and the one attempted — is for the PC to read
   the ink colour off the captured frame near the injected pen point and send
   three bytes per stroke. **That code was part of the reverted batch.** The
   stroke geometry itself is already on the tablet, so sending it back buys
   nothing, and tile-based approaches only speed up the correction rather than
   the first mark.
3. **The cursor crosshair** — section 6.
4. **Connection selector in the window** (auto / USB / Wi-Fi). Automatic picks
   correctly today, so this is convenience.
5. **The Ugreen hub does not pass data** — no `VID_12D1` device appears through
   it. Direct cable works; Wi-Fi works better.

---

## 9. How to work on this

- **Measure, do not argue.** Every real win in this project came from an A/B on
  the actual hardware, and every confident guess that skipped one was wrong —
  including several that shipped regressions and one that cost a needless
  reboot.
- **Verify the APK actually installed.** Stop the server first and look for
  "Success", not just "Performing Streamed Install". Do not verify by grepping
  the `.apk` — it is a compressed archive; unzip `classes*.dex` and grep those.
- **Do not force-kill the server** if you can avoid it; the launcher posts
  `WM_APP+2` and waits.
- **Inherited defaults deserve the same suspicion as inherited code.** A merge
  from another agent silently replaced a pressure curve Omar had personally
  tuned; the code was better and the value was worse, and he felt it instantly.
- **On delegation:** external agents (Codex, Antigravity, ox-alpha, Kimi) fail
  silently when given a long multi-line prompt on the Windows command line —
  they answer short prompts and die on large ones. Put the brief in a file and
  pass a one-line instruction to read it. Antigravity additionally runs in its
  own scratch directory and needs `--add-dir`, and soft-denies tool permissions
  in print mode. Their research was genuinely useful but contradicted itself on
  the biggest question; measurement settled it. Archived under `docs/research/`.
- Omar reviews locally and says "تمام" before anything ships. Reply in Egyptian
  Arabic with English technical terms, short and consistent.
