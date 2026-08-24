# SuperClone — Handover

For an agent or developer picking this up cold. Written 2026-08-24 after a full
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

```powershell
# everything, one command - waits for the tablet, starts the server, opens the app
powershell -ExecutionPolicy Bypass -File "SuperClone\Start SuperClone.ps1"
```

| What | Where |
|---|---|
| Ready-to-run package | `SuperClone\` |
| Server source | `WindowsServer\` (VS2022, `SuperCloneServer.sln`) |
| Client source | `AndroidClient\` (`gradlew assembleDebug`) |
| Driver source | `WindowsDriver\` (IddCx UMDF2, test-signed) |
| Rebuild the package | `tools\Package.ps1` |
| Install the driver | `tools\InstallDriver.ps1` |

Server flags: `--display N|auto-virtual`, `--list-displays`, `--list-encoders`,
`--quality sharp|balanced|smooth`, `--encoder auto|qsv|nvenc`, `--codec hevc`,
`--no-usb`, `--console`, `--test-pattern`, `--wifi-port N`.
`SUPERCLONE_BITRATE` (Mbit/s) overrides the bitrate.

The window is the default. `--console` gives the old terminal, which is what you
want while debugging because every measurement lands there.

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
| `WindowsServer/Main.cpp` | One 509-line function driving the whole pipeline. Settings changes reuse its hot-plug teardown. |
| `WindowsServer/StatusBoard.h` | The only channel between pipeline and UI. Pipeline never blocks on the window. |
| `WindowsServer/AppUi.cpp` | Window and tray, on its own thread with its own message loop. |
| `AndroidClient/.../InkOverlay.kt` | Draws the stroke locally so the round trip is not what you feel. |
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
overlay draw 0.4ms.

**Wi-Fi matches or beats the USB cable here.** Same content, 25s each: tablet
received 59.9–60.1 fps on Wi-Fi against 52.2–60.1 on USB, shorter receive queue,
zero dropped frames. The constraint on the cable is **adb's tunnel**, not USB.
Same cause: `adb install` never completes while the server is streaming through
the same tunnel — it prints "Performing Streamed Install", hangs, and silently
leaves the old APK running. **Stop the server before installing.** Several
client changes appeared to do nothing for exactly this reason.

**Force-killing the server wedges pen injection system-wide.** `taskkill /F`
never runs `DestroySyntheticPointerDevice`. After dozens of force-kills,
`InjectSyntheticPointerInput` kept returning TRUE while the cursor stayed frozen
at one coordinate — injections accepted, nothing moved. `SetCursorPos` still
worked, which is how it was isolated. **A reboot clears it.** Do not force-kill
this process; let it exit.

**120Hz on the MatePad is blocked by the vendor.** `preferredDisplayModeId`
works and reaches SurfaceFlinger (`AGPService FrameRateManager ... sf: 120`),
then Huawei's layer logs `final refresh rate 60` and pins the 60Hz mode. Not
reachable from the app.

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
2.2–2.3ms) — measured, not argued. oneVPL and Intel Media SDK do not support
Gen9 and are discontinued. A three-stage threaded pipeline was built and
measured slower (43 -> 27 fps). `QualityVsSpeed=0` beats 90 (1.84ms vs 2.34ms).
Release is no faster than Debug; the work is GPU-bound. Amyuni's virtual display
driver is a dead end without their own installer tool.

---

## 6. Open work

1. **Connection selector in the window** (auto / USB / Wi-Fi). Automatic works
   well, so this is convenience. Omar asked for it.
2. **Settings do not persist** across restarts.
3. **The ink overlay's fade** — see section 5 for the shape the fix must take.
4. **Fresco's own brush smoothing has never been tested with it disabled.**
   Asked repeatedly, never confirmed. If it is on, it is deliberate trailing
   that is not ours and could be a large share of what is left.
5. **The Ugreen hub does not pass data** — no `VID_12D1` device appears when the
   tablet is connected through it. Direct cable works.

---

## 7. How to work on this

- **Measure, do not argue.** Every real win this session came from an A/B on the
  hardware, and every confident guess that skipped one was wrong. The three
  external agents consulted (Codex, 0x Alpha, Antigravity) all failed
  technically and contributed nothing; the numbers did the work.
- **Verify the APK actually installed.** Stop the server first and look for
  "Success", not just "Performing Streamed Install".
- **Do not force-kill the server.** See section 5.
- Omar reviews locally and says "تمام" before anything ships. Reply in Egyptian
  Arabic with English technical terms, short and consistent.
