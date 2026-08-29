# Live test, 2026-08-29 — what the device and the logs actually say

Measured on the tablet (pid 15020) and the running server (pid 21368,
`WindowsServer/x64/Release`, correct path) with Omar at the machine.

## A correction I owe first

My first reading of the log said the tablet was flipping between the front
and back cameras on its own. It was not. Seven camera opens landed in three
minutes because Omar and I were clicking the same dashboard at the same
time. Forty-five seconds with nobody touching it produced zero switches.
There is no oscillation loop. The finding was an artifact of two people
driving one control surface.

## Confirmed defects

### 1. Back camera is upside down; front is correct

Omar saw it and the log agrees:

    SuperClone_CameraFront: sensor=270 device=90 -> rotate 0     correct
    SuperClone_CameraBack:  sensor=90  device=90 -> rotate 180   upside down

`cameraQuarterTurns` in `MirrorState.kt` adds the device rotation for
back-facing sensors:

    else (sensorOrientation + deviceRotationDegrees) % 360

At sensor=90, device=90 that yields 180. The standard Camera2 correction
subtracts for back-facing lenses — `(sensor - device + 360) % 360` — which
yields 0, matching what Omar sees. The front branch already produces 0 here
and Omar confirms front is right, so only the back branch is wrong.

Verified at one device rotation (90°) only. Many formulas fit a single data
point; before changing it, confirm at 0/180/270 by rotating the tablet. The
last time I fixed this arithmetic from theory I got it backwards and Omar
had to measure it for me.

### 2. The dashboard is buried under the video window

`SuperClone - Tablet` opens at -8,-8 sized 1936x1035 on the primary display.
The dashboard sits at 52,52 sized 500x712 — entirely underneath it.
`SetForegroundWindow` from outside the process did not raise it either. This
is why the controls felt lost: they are all present, and unreachable.

### 3. The Live row is still half-hidden

The status block is invalidated as `RECT{0,0,470,186}` while the Live row
draws at y≈213, and the TRANSPORT section heading is painted over it. The
row reads `Live  58 fps  40.3 Mbit/s  encode 4.6 ms` with its bottom half
clipped. The earlier one-line merge did not fix this; it moved it.

### 4. The source row asserts a source while the direction is forward

Captured with direction on `PC → Tablet`, the WHAT THE TABLET SENDS row
still showed `Back camera` checked. Nothing is sending a back camera. Spec
§7 forbids the window asserting something untrue; a forward direction should
leave that row inert, not stale.

## Forward quality: the setting works, the feedback does not

Measured by clicking each and reading the Live row:

| Profile  | fps | bitrate      | encode |
|----------|-----|--------------|--------|
| Sharp    | 58  | 40.3 Mbit/s  | 4.6 ms |
| Balanced | 51  | 17.2 Mbit/s  | 3.3 ms |
| Smooth   | 59  | 12.7 Mbit/s  | 7.5 ms |

A 3.2x bitrate spread is not nothing — the pipeline genuinely rebuilds at
1.00 / 0.75 / 0.60 scale. Omar's report that the three feel identical is
about what the window tells him, not about what the encoder does:

- No transient indicator. The mirror profile has a pending headline; the
  forward quality has none, so a click produces no visible acknowledgement.
- The Live row shows encode milliseconds in forward mode but never the
  encoded resolution, so the one number that would show the difference is
  the one number missing.
- The only honest report is `[settings] applying: quality=N` on stdout, and
  the shortcut launches the exe with no console redirection, so that line
  reaches nobody.

Two of the three are display defects. Whether 1440x810 upscaled to a
2456x1600 panel is *visibly* softer than 1920x1080 is a separate question
that needs a side-by-side on real text, not a bitrate reading.

## Not yet investigated

Omar reports the connection dropped after the camera test ("بعد كده فصلوا
تاني"). The recorder was running but the drop is not yet traced.
