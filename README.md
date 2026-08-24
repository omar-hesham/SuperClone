# SuperClone

Turns a Huawei MatePad 11.5 (2200x1440) into a second display for a Windows 11 PC,
with touch/stylus forwarded back to the PC. USB-first (stable, low latency via an
`adb reverse` tunnel — the same transport family scrcpy and SuperDisplay use), with
Wi-Fi fallback.

## Components

| Directory | What it is |
|---|---|
| `WindowsServer/` | C++ PC server: DXGI capture → H.264 (Media Foundation, WIP) → typed TCP protocol. Manages adb: device watch, reverse-tunnel install/repair, unauthorized/unplug handling. |
| `AndroidClient/` | Kotlin client: connection manager (USB → Wi-Fi priority, expo backoff), MediaCodec decoder, touch forwarding. |
| `WindowsDriver/` | IddCx UMDF2 virtual-monitor driver scaffold (2456x1600@120Hz), not yet built/integrated (needs WDK). |
| `tools/VirtualDisplay.ps1` | Add / Remove / Status / Diagnose for the Amyuni virtual display devnode (Extend mode). |

## Protocol (v1)

TCP, all fields big-endian. Every message: `frameLen(u32) type(u8) flags(u8) seq(u32) payload`.
Types: HELLO / HELLO_ACK / REJECT / VIDEO_FRAME / INPUT_EVENT / PING / PONG / DISCONNECT.
Handshake magic `SCLN`, heartbeat 1s (dead at 3s), SPS/PPS+IDR forced on every (re)connect.
Input coordinates are normalized 0..1. Full spec: `WindowsServer/Protocol.h` + `AndroidClient/.../protocol/`.

Ports: USB listener `127.0.0.1:8080` (dynamic fallback; the tablet always dials its own
`127.0.0.1:8080` through the adb tunnel). Wi-Fi listener `0.0.0.0:8081`.

## Build

- **Server:** open `WindowsServer/SuperCloneServer.sln` in VS2022, or
  `MSBuild SuperCloneServer.sln -p:Configuration=Debug -p:Platform=x64`.
- **Client:** open `AndroidClient/` in Android Studio (AGP 8.7.3, compileSdk 35), or
  `gradle :app:assembleDebug`.

## Run

**One command.** Plug the tablet in, then:

```powershell
powershell -ExecutionPolicy Bypass -File "tools\Start-SuperClone.ps1"
```

It waits for the tablet, starts the server on the virtual display, launches the app, and
stops everything on Ctrl+C. Options: `-Quality sharp|balanced|smooth`, `-Display N`,
`-Bitrate 42` (Mbit/s).

### Where things live

| What | Path |
|---|---|
| Server executable | `WindowsServerd\Debug\SuperCloneServer.exe` |
| Android APK | `AndroidClientppuild\outputspk\debugpp-debug.apk` |
| Launcher | `tools\Start-SuperClone.ps1` |
| adb | `%LOCALAPPDATA%\Android\Sdk\platform-toolsdb.exe` |

### By hand, if you prefer

1. On the tablet (one-time): Settings → About → tap Build number 7x → Developer options →
   enable **USB debugging**. Use a **data** cable.
2. Plug the tablet in, accept the RSA prompt ("Always allow").
3. `SuperCloneServer.exe --display auto-virtual --quality sharp`. Watch for `[adb] USB-READY`.
4. Launch **SuperClone Client** on the tablet — it auto-connects over USB.
   Tap the status card to set a Wi-Fi fallback IP (PC's LAN address, port 8081).

Server flags: `--display N|auto-virtual`, `--list-displays`, `--quality sharp|balanced|smooth`,
`--encoder auto|qsv|nvenc`, `--wifi-port N`, `--test-pattern`, `--help`.
`SUPERCLONE_BITRATE` (Mbit/s) overrides the bitrate.

### Reinstalling the Android app

Build with `gradlew assembleDebug`, then **stop the server first** — `adb install` never
completes while 42 Mbit/s of video is going through the same adb tunnel; it prints
"Performing Streamed Install", hangs, and silently leaves the old APK running.

```powershell
adb install -r AndroidClientppuild\outputspk\debugpp-debug.apk
```

### Extend mode (tablet as a real third display)

Mirror mode duplicates an existing monitor. Extend mode makes Windows treat the
tablet as an additional display so Fresco can be dragged onto it.

**One-time setup** (elevated PowerShell, in `tools/`):

```powershell
.\VirtualDisplay.ps1 -Action Add      # creates the Amyuni usbmmIdd devnode,
                                      # writes mode lists, verifies attach
.\VirtualDisplay.ps1 -Action Diagnose # full state dump when something is off
```

If `-Action Add` reports that no monitor attached (expected without the vendor
tool — see below), obtain `deviceinstaller64.exe` (Amyuni USB Mobile Monitor
package / ships with SuperDisplay) and run from an elevated prompt:

```powershell
deviceinstaller64.exe enableidd 1     # commands the driver to attach its monitor
.\VirtualDisplay.ps1 -Action Status   # must now list a third display
```

Then set the new display to **Extend these displays** once in Windows Display settings.

**Every session:** start the server with

```powershell
SuperCloneServer.exe --display auto-virtual
```

`--display auto-virtual` picks the monitor sitting on a *virtual / indirect*
adapter automatically — identified by its DXGI adapter description matching
`virtual`, `indirect`, `idd`, `spacedesk`, `superdisplay`, `amyuni`,
`parsec-vdd` or `mirroring` (case-insensitive), never a physical GPU. If no
such adapter exists it waits up to 30 s (so you can run `-Action Add`
afterwards) and then falls back to the primary with a clear message.
Hot-plug is handled: if the captured display vanishes mid-session the server
tears capture down gracefully and re-acquires it by device name (or re-scans
for the virtual adapter) when it returns, refreshing stream size, injection
origin and forcing an IDR on resume.

**Why the vendor tool is still needed (investigated):** the Amyuni UMDF driver
loads cleanly on its own (devnode OK, WUDF host running, IddCx extension chain
`usbmmIdd → IddCx0102 → IddCx.dll` intact, `IndirectKmd` filter up, adapter
visible in Win32_VideoController) but it attaches its monitor only when a
user-mode client sends an enable command to the control device it exposes
(`\Device\UsbmmIddDriver`). Its INF never writes the mode list either (the
AddReg lives in the WDF section where SetupAPI ignores it — this script writes
it manually). No registry value substitutes for the command: until the control
device exists there is nothing to command. `VirtualDisplay.ps1 -Action Status`
probes exactly this and tells you which side of the line you are on.

**Resolution constraint:** the Amyuni adapter tops out at the modes in its
INF list (practically ≤2560x1440); the MatePad's native 2456x1600 is NOT
among them, so Extend shows a slightly scaled picture. Reaching true
2456x1600 needs our own IddCx driver (`WindowsDriver/`), which requires the
WDK + test-signing (Secure Boot is already off).

**Pen math note:** injection adds the captured monitor's virtual-desktop
origin (`CaptureManager::OriginX/Y`) to normalized pixel coordinates. This is
correct for negative origins too — a display placed left of/above the primary
has negative x/y and `InjectSyntheticPointerInput` accepts virtual-desktop
coordinates, so strokes land on the extended screen regardless of placement.

adb is auto-discovered: `SUPERCLONE_ADB` env var → `%LOCALAPPDATA%\Android\Sdk\platform-tools\adb.exe` → `PATH`.

## Hardware verification gate (run once on the real MatePad)

- [ ] Developer options + USB debugging exist on this HarmonyOS build
- [ ] `adb devices -l` shows the tablet as `device` (not `unauthorized`)
- [ ] `adb reverse tcp:8080 tcp:8080` is accepted; `adb reverse --list` shows it
- [ ] Client app connects over USB and the frame counter climbs (`--test-pattern`)
- [ ] Query AVC decoder caps before trusting 2200x1440@120 (panel Hz ≠ decoder fps)

## Roadmap

M3: real H.264 encoder (Media Foundation hardware MFT) → M4: input injection
(`InjectSyntheticPointerInput`, pen pressure) → M5: pairing/metrics → M6: 120Hz + IddCx
virtual-monitor integration. Full plan and failure-mode table in the project plan file.
