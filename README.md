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
| `WindowsDriver/` | IddCx UMDF2 virtual-monitor driver scaffold (2200x1440@120Hz), not yet built/integrated. |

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

1. On the tablet (one-time): Settings → About → tap Build number 7x → Developer options →
   enable **USB debugging**. Use a **data** cable.
2. Plug the tablet in, accept the RSA prompt ("Always allow").
3. Start `SuperCloneServer.exe` (add `--test-pattern` to exercise the transport while the
   encoder is still a stub). Watch for `[adb] USB-READY`.
4. Launch **SuperClone Client** on the tablet — it auto-connects over USB.
   Tap the status card to set a Wi-Fi fallback IP (PC's LAN address, port 8081).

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
