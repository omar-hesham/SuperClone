# softcam (vendored binary)

`softcam.dll` is a DirectShow virtual-camera source filter, MIT licensed,
from [tshino/softcam](https://github.com/tshino/softcam). It is what makes the
tablet's stream appear to Windows as a selectable camera.

We keep the built x64 DLL here because the copy that was registered on this
machine lived under `%TEMP%`, which is not a place a registered COM server can
safely live — a temp sweep would leave the registry pointing at nothing.

## How SuperClone uses it

`WindowsServer/VirtualCamera.cpp` loads the DLL at run time with
`LoadLibrary` and calls its sender API (`scCreateCamera`, `scSendFrame`,
`scIsConnected`, `scDeleteCamera`). Nothing links against it, so a machine
without softcam runs SuperClone normally and simply does not offer a camera.

It looks for the DLL beside `SuperCloneServer.exe` first, then falls back to
whatever path the registry has for the registered filter.

## Registration

Registration is a system-wide change and needs an elevated prompt, so
SuperClone never does it on its own:

```
regsvr32 "<path>\softcam.dll"
```

Registering from a stable path (this directory, or beside the exe) is worth
doing once; the currently registered copy points into `%TEMP%`.

## Known limits

- **Chrome is expected not to list it.** Chromium enumerates cameras through
  Media Foundation and only falls back to DirectShow when Media Foundation
  finds no camera at all. A software DirectShow filter never appears in Media
  Foundation enumeration, and this machine has a real webcam, so the fallback
  does not trigger. Not a bug in this code.
- **Zoom and OBS enumerate DirectShow directly** and are expected to list it.
- **New Teams is unverified.** It is Media-Foundation-centric and has a
  history of ignoring unsigned virtual cameras.
- **32-bit applications cannot load the x64 DLL.** Only the x64 build is
  vendored here; a 32-bit consumer would need the Win32 build as well.
- **No audio.** A virtual audio endpoint needs a signed driver, which is out
  of scope.
