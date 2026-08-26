# SuperClone — Handover

For an agent or developer picking this up cold. Written 2026-08-24, after a full
measurement session on the real hardware.

---

## 1. What this is

A Windows app plus an Android app that turn Omar's **Huawei MatePad 11.5** into a
**third display and pen tablet** for his Windows 11 PC. The end use that matters:
**drawing in Adobe Fresco**. Drawing latency and pen feel are the top quality
metric — video smoothness is secondary and is already acceptable to him.

Omar owns SuperDisplay, spacedesk and Duet, has used them, and they work. His
blocker is that they are paid and his trials expired. **Never suggest "just use
SuperDisplay"** — that has already been litigated.

**Current goal: make it perfect on Omar's own machine.** Productisation is
deferred (see `docs/PRODUCTION-PLAN.md`) because the budget right now is zero.

---

## 2. Run it

**Double-click the SuperClone icon on the desktop.** That is the whole
procedure. It launches the server, which opens its own window; no console.

```powershell
# equivalent, and it also waits for the tablet and launches the client app
powershell -ExecutionPolicy Bypass -File "SuperClone\Start SuperClone.ps1"
```

| What | Where |
|---|---|
| Ready-to-run package | `SuperClone\` |
| Desktop shortcut | `%USERPROFILE%\OneDrive\Desktop\SuperClone.lnk` — drives the packaged launcher with `-InstallApp`, so one double-click also refreshes the tablet APK. Regenerate with `tools\CreateDesktopShortcut.ps1`. |
| Saved settings | `%LOCALAPPDATA%\SuperClone\settings.ini` — deliberately outside the package, so `SuperClone\` stays deletable |
| Server source | `WindowsServer\` (VS2022, `SuperCloneServer.sln`) |
| Client source | `AndroidClient\` (`gradlew assembleDebug`) |
| Driver source | `WindowsDriver\` (IddCx UMDF2, test-signed) |
| Rebuild the package | `tools\Package.ps1` |
| Install the driver | `tools\InstallDriver.ps1` |

Server flags: `--display N|auto-virtual`, `--list-displays`, `--list-encoders`,
`--quality sharp|balanced|smooth`, `--encoder auto|qsv|nvenc`, `--codec hevc`,
`--no-usb`, `--console`, `--test-pattern`, `--wifi-port N`.
`SUPERCLONE_BITRATE` (Mbit/s) overrides the bitrate.

### The window

The window is the default; `--console` restores the terminal, which is what you
want while measuring because every number lands there. It runs on its own thread
with its own message loop and talks to the pipeline only through
`StatusBoard.h` — the capture loop never blocks on the UI and does not know a
window exists.

Live options, all applied without restarting:

| Control | Effect |
|---|---|
| Mode: Drawing / Viewing | Drives the bitrate. Drawing gives the encoder room; section 5 explains why that matters far more than it sounds. |
| Quality: Sharp / Balanced / Smooth | Encode scale (1.0 / 0.75 / 0.60). The display stays at full resolution either way. |
| Extend / Clone | Which output gets captured. Item 0 is the virtual display; picking a real monitor mirrors it. |

Applying a change reuses the hot-plug teardown in `Main.cpp` rather than adding
a second rebuild path. Settings persist; a command-line flag overrides the file
for that run.

---

## 3. Architecture in one pass

```
PC:  DXGI Desktop Duplication  ->  D3D11 VideoProcessor BGRA->NV12
     ->  Intel Quick Sync H.264 (async MFT)  ->  typed TCP framing
     ->  USB (adb reverse tunnel, 127.0.0.1:8080)  or  Wi-Fi (0.0.0.0:8081)

Tablet:  MediaCodec -> SurfaceView, plus a local ink overlay
         pen/touch -> typed input messages -> PC

PC:  InjectSyntheticPointerInput (PT_PEN, real pressure) into the captured
     display's coordinate space
```

Key files, and why each exists:

| File | Why it matters |
|---|---|
| `WindowsServer/CompositionPin.cpp` | Stops Windows blinding Desktop Duplication. Read section 5. |
| `WindowsServer/Encoder.cpp` | Async MFT with a real `IMFAsyncCallback`. Codec selectable. |
| `WindowsServer/Main.cpp` | One ~530-line function driving the whole pipeline. Settings changes reuse its hot-plug teardown. |
| `WindowsServer/StatusBoard.h` | The only channel between pipeline and UI. Pipeline never blocks on the window. |
| `WindowsServer/AppUi.cpp` | Window and tray, own thread, own message loop. |
| `WindowsServer/Settings.cpp` | Four values, plain key=value. Not a config system. |
| `WindowsServer/InputInjector.cpp` | Pen injection. Read the virtual-desktop trap in section 5 before touching it. |
| `AndroidClient/.../InkFrontBuffer.kt` | Local ink through the display front buffer, with prediction. The low-latency path. |
| `AndroidClient/.../InkOverlay.kt` | Classic-View fallback behind the `LocalInk` interface. |
| `AndroidClient/.../VideoDecoder.kt` | Output drains on a dedicated thread. Read section 5. |

---

## 4. Where the time actually goes (all measured)

| Stage | Cost |
|---|---|
| Pen samples on the wire | 240/s, worst gap 16ms |
| Capture | 60/s, zero timeouts |
| Encode | 2–3ms |
| Send | 0.28ms |
| On the tablet, submit to surface | 7–10ms |
| Display | 60Hz, fixed by the vendor |

Encode is **not** the bottleneck and has not been for a while. If you are
optimising, the tablet-side and display-side numbers are what is left.

---

## 5. Things that cost hours to learn. Do not re-derive these.

**Independent flip blinds Desktop Duplication.** Once a DirectX app (Fresco,
games, anything with a flip swapchain) is the only thing updating an output,
Windows scans it out directly, DWM stops composing, and `AcquireNextFrame`
returns `WAIT_TIMEOUT` forever. Measured: capture decayed 25 -> 43 -> 14 -> 1.3
-> 0 fps while Omar was drawing, so his ink never came back at all. Fixed by
`CompositionPin`: a near-invisible topmost window on the captured output.
**Presence alone is not enough** — a static pin still measured 0/s. It must keep
changing, and its cadence is a hard ceiling on the whole system: `WM_TIMER` at
16ms is coalesced to ~38Hz and capture measured exactly 38/s to match. It now
flips alpha at 125Hz off a high-resolution waitable timer.

**Bitrate is the biggest encode-latency lever, by far.** Identical high-motion
content: 12 Mbit/s -> encode **197.97ms**, 3.4 fps. 45 Mbit/s -> encode
**3.60ms**, 59.1 fps. A fixed-function encoder is cheap with bits to spend and
pathological when CBR squeezes a high-entropy frame — which is exactly what a
fast brush stroke is. Default is 50 Mbit/s at 1080p, clamped 30–80.

**`InjectSyntheticPointerInput` measures from the VIRTUAL DESKTOP origin, not
the primary monitor.** They are the same point only while every display sits at
a non-negative coordinate, which held for this whole project until the virtual
display was dragged LEFT of the primary. The desktop origin became (-1640, 0)
and every injection landed 1640px away: events arrived at 240/s, coordinates
were inside the captured display, the call returned TRUE, and nothing moved.
Subtract `GetSystemMetrics(SM_XVIRTUALSCREEN/SM_YVIRTUALSCREEN)`. **The
diagnostic that found it** was logging `GetCursorPos()` immediately after each
injection: y matched exactly every time and x was out by precisely 1640, the
virtual display's width. A number that exact is not a timing artifact. The first
diagnosis — leaked synthetic pointer devices from repeated `taskkill /F` — was
wrong and cost a pointless reboot.

**A remembered display index can outlive the monitor it named.** The virtual
display was `DISPLAY24` before a reboot and `DISPLAY8` after. A stale saved
index sent the whole program into test-pattern mode; it now degrades to
auto-virtual and says so.

**The decoder must be drained on its own thread.** Draining only after
submitting the next input left every frame sitting in the codec for the rest of
the frame interval: 17.9ms average, 42ms worst, against 1.4ms of actual decode.
A dedicated drain thread took that to 7.4ms / 21ms.

**The local ink overlay is what makes drawing feel instant** — and it was dead
code for most of this project. It existed, was in the view tree, and nothing
ever called `onDown`/`onMove`/`onUp`. Once wired, two more traps: it drew
**white** on Fresco's white canvas, and it faded per-segment so the start of a
fast circle vanished while the end was still being drawn. Two attempts to fix
that fade regressed hard — keeping thousands of sub-paths alive, then one
unbounded accumulating Path, both choked the UI thread badly enough that Omar
read it as the connection dropping. **The correct fix is rasterising committed
ink into an offscreen bitmap and blitting it — O(1) per frame — not replaying
geometry.** Baseline to beat, measured in the good version: touch handler 23us,
overlay draw 0.4ms. That fix has since landed, along with two things that go
further — see the next entry.

**The display path is not a floor, and part of the answer is perceptual.** This
was my blind spot: having established the tablet runs at a vendor-locked 60Hz, I
treated everything downstream of the decoder as fixed and stopped looking. It is
not. A normal `View` waits for Choreographer vsync and then queues behind
SurfaceFlinger's buffer chain — 30-50ms from event to photons regardless of how
fast the draw code is. `androidx.graphics`'s `CanvasFrontBufferedRenderer`
(`InkFrontBuffer.kt`) writes each stroke piece into the buffer the panel is
scanning out right now, and the MatePad supports it; `InkOverlay.kt` remains as
the classic-View fallback behind the shared `LocalInk` interface for devices
that fail `isValid()` or predate API 29.

Even at zero software cost, digitizer-to-glass is ~25-35ms of physics. Native
stylus apps hide it by extrapolating the trajectory and drawing where the tip
WILL be, and so do we now: EMA-smoothed velocity times a lead time, capped in
pixels, snapping back to the true endpoint on ACTION_UP so a stroke never ends
ahead of the pen. Tunable live without a rebuild via `Settings.Global`
(`superclone_predict_ms`, `superclone_max_lead_px`, `superclone_ink_decay_ms`),
which is the right shape for anything whose correct value is a matter of feel.

**Wi-Fi matches or beats the USB cable here.** Same content, 25s each: tablet
received 59.9–60.1 fps on Wi-Fi against 52.2–60.1 on USB, shorter receive queue,
zero dropped frames. The constraint on the cable is **adb's tunnel**, not USB.
Same cause: `adb install` never completes while the server is streaming through
the same tunnel — it prints "Performing Streamed Install", hangs, and silently
leaves the old APK running. **Stop the server before installing.** Several
client changes appeared to do nothing for exactly this reason.

**Two launchers pointing at different binaries is how "my change did nothing"
happens.** `tools\Start-SuperClone.ps1` ran `x64\Debug` while the package ships
Release. It is now a thin wrapper over the packaged script so there is one
answer to "which exe is real". Related: the desktop shortcut must drive the
launcher, not the bare exe — only the launcher can refresh the tablet APK, and
only it knows to do that BEFORE the server saturates adb.

**`Process.MainWindowHandle` lies for this process.** With the app window hidden
to the tray, Windows reports the topmost `CompositionPin` instead, so anything
posted there disappears into `DefWindowProc`. Find the window by class name.
(And in PowerShell, `FindWindow` with a bare `$null` title marshals as an empty
string and matches only untitled windows — use `[NullString]::Value`.) The
server now accepts `WM_APP+2` as a polite quit, which is what the launcher uses
instead of `Stop-Process -Force`.

**Two Win32 paint traps, both of which this code hit.** Creating a GDI brush
inside a paint handler leaks one object per paint — at two paints a second that
is 7,200 an hour against a 10,000-object process limit, so the window starts
failing to draw after about ninety minutes of uptime. And a parent that paints
its whole client area underneath child controls, without `WS_CLIPCHILDREN` and
without double buffering, is what visible flicker actually is.

**120Hz on the MatePad is blocked by the vendor, and this has now been chased
to the end.** Everything an app is allowed to do has been tried and measured:

- `preferredDisplayModeId` reaches SurfaceFlinger, which reports `sf: 120`.
  Huawei's `AGPService FrameRateManager` then logs `final refresh rate 60`.
- `Surface.setFrameRate(120f, ..., CHANGE_FRAME_RATE_ALWAYS)` on both the video
  and ink surfaces **executes successfully with no exception on API 31** - and
  the display stays at 60.00fps across ten samples while streaming. The call is
  accepted and ignored.
- `peak_refresh_rate` is already `120.0` in system settings, so that is not the
  gate either. `min_refresh_rate` is 0.
- The panel genuinely supports 60/90/120 and does switch modes live - it hits
  90 briefly during app launch, then settles back to 60.

The mechanism is a per-package classification: the vendor log carries
`currPkgName - <pkg>, type - N, lcdFps - M`, and this app is always `type = -1`
(unclassified) while e.g. YouTube is `type = 8`. The decision chain is visible
in one line: `sf: 120` -> `limited by highVotesFps 90` -> `final refresh rate 60`.

The vote code stays in `MainActivity.voteForHighRefreshRate` and `InkFrontBuffer`
because it is the documented, correct thing to do and would work on a device
whose vendor does not override it. On this tablet it buys nothing. Treat 60Hz as
a hard constraint and budget the two vsync waits accordingly.

**Enabling the Quadro P3000 breaks screen capture entirely.** With it enabled,
`DuplicateOutput` returns `DXGI_ERROR_UNSUPPORTED` from every adapter, Intel
included. It stays disabled. Its NVENC MFT remains registered but fails to
activate (0x8000ffff), which is why the encoder walks a candidate list.

**Dismissed Windows Firewall prompts create permanent BLOCK rules.** Six of them
accumulated under the name `supercloneserver` and killed Wi-Fi completely; block
outranks allow, so an explicit allow rule for 8081 changed nothing. The
signature was in the client log: USB failed with ECONNREFUSED immediately while
Wi-Fi timed out after 3000ms — dropped packets, not a closed port.

**Settled, do not revisit:** HEVC is measurably slower here (2.5–5.1ms against
2.2–2.3ms) — measured, not argued, with Intel's H265 MFT present and usable.
`--list-encoders` enumerates every hardware encoder and whether it actually
activates; `--codec hevc` remains for retesting on better silicon, though the
client decoder side is wired but unfinished (HEVC needs VPS handling). oneVPL
and Intel Media SDK do not support Gen9 and are discontinued. A three-stage
threaded pipeline was built and measured slower (43 -> 27 fps).
`QualityVsSpeed=0` beats 90 (1.84ms vs 2.34ms). Release is no faster than Debug;
the work is GPU-bound. Amyuni's virtual display driver is a dead end without
their own installer tool.

---

## 6. Open work

1. **Fresco's own brush smoothing has never been tested with it disabled.**
   Asked five times, never confirmed. Costs thirty seconds and no code.
2. **Connection selector in the window** (auto / USB / Wi-Fi). Automatic picks
   correctly today, so this is convenience.
3. **The Ugreen hub does not pass data** — no `VID_12D1` device appears when the
   tablet is connected through it. Direct cable works; Wi-Fi works better.

Done since this was first written: the ink overlay now rasterises into aging
scratch layers, renders through the display front buffer, and predicts ahead of
the tip. See section 5.

---

## 7. Branching, and the rule that produced it

`main` holds a state Omar has drawn on and confirmed works. **Work happens on
`dev` or a topic branch; `main` only moves after he has tested.** Tag
`known-good-2026-08-26` marks the last such state.

The rule exists because three changes went in together - a GPU readback per
pen-down, cursor suppression in the same path, and a driver-level cursor plane -
and every pen touch then dropped the connection. Reverting all three fixed it
and told us nothing about which one was wrong.

Two things to carry from that:

- **One change at a time in the pen path, tested with the pen before the next
  one.** This path is where every regression in this project has landed.
- **Test the thing that actually broke.** A 45-second stability run looked
  perfectly clean and meant nothing, because it watched video with nobody
  drawing - and drawing was the trigger.

Driver changes have their own trap: **Windows silently declines a driver whose
`DriverVer` is not strictly newer.** It reports success and keeps running the
old binary. Bump the version on every driver change, including a revert, or the
revert will not install either.

---

## 8. How to work on this

- **Measure, do not argue.** Every real win came from an A/B on the hardware,
  and every confident guess that skipped one was wrong — including two of mine
  that shipped regressions and one that cost a needless reboot.
- **Verify the APK actually installed.** Stop the server first and look for
  "Success", not just "Performing Streamed Install".
- **Do not force-kill the server** if you can avoid it; let it exit.
- Omar reviews locally and says "تمام" before anything ships. Reply in Egyptian
  Arabic with English technical terms, short and consistent.
