# ControlAgent — shell-uid input-injection agent (K0)

A tiny standalone Java program compiled to a DEX. It is launched on the device
via `app_process` under the **shell** uid, where `com.android.shell` already has
`INJECT_EVENTS` granted. It proves **our** code (not the `input` binary) can
inject input events by calling the hidden `InputManager.injectInputEvent`
through reflection.

This is a NEW standalone component. It is **not** part of the APK runtime and
does not touch any existing project file.

## What K0 does

On launch it injects a single test TAP at absolute screen coordinates passed as
argv, then exits:

```
Injector tap <x> <y>
```

A tap = one `MotionEvent.ACTION_DOWN` (source `SOURCE_TOUCHSCREEN`) followed by
one `ACTION_UP`, both injected with `INJECT_INPUT_EVENT_MODE_ASYNC` (0) and a
short sleep between them. Uses `SystemClock.uptimeMillis()` for event times.

## Hidden-API resolution (reflection only)

So the source compiles against a stock `android.jar`:

1. **Primary (scrcpy-proven):** hidden static
   `android.hardware.input.InputManager.getInstance()` →
   `injectInputEvent(InputEvent, int)`.
2. **Fallback:** reflect `android.hardware.input.IInputManager` via
   `android.os.ServiceManager.getService("input")` and call its
   `injectInputEvent` through the Stub proxy.

`getInstance()` is preferred because it is the exact path scrcpy's
`InputManager` wrapper uses.

## Build

Run from the repo root (PowerShell):

```powershell
powershell -ExecutionPolicy Bypass -File ControlAgent/build-agent.ps1
```

The script:
- picks the highest `android-*` platform `android.jar` under
  `%LOCALAPPDATA%\Android\Sdk\platforms`,
- `javac -source 1.8 -target 1.8 -bootclasspath <android.jar> -d build/classes`,
- dexifies with the newest `d8` under
  `%LOCALAPPDATA%\Android\Sdk\build-tools`,
- prints the final DEX path `ControlAgent/build/classes.dex`.

Requires a normal Android SDK install (platform + build-tools). No Gradle, no
Android plugin — compiled standalone.

## Deploy & launch on the device

```bash
adb push ControlAgent/build/classes.dex /data/local/tmp/scln-agent.dex

adb shell CLASSPATH=/data/local/tmp/scln-agent.dex app_process /system/bin \
    com.superclone.control.Injector tap <x> <y>
```

`app_process` runs the DEX as the **shell** uid, so `INJECT_EVENTS` is already
granted (verified on the Huawei MatePad 11.5, HarmonyOS/Android 12 / API 31).

A successful run prints to stdout:

```
INJECTED tap <x> <y>
```

and exits `0`. On failure the exception goes to stderr and the process exits
non-zero.

## Next stages (not in K0)

- A listening socket so the PC driver can stream continuous motion/key events.
- Pen/stylus injection with `SOURCE_STYLUS` and pressure/tilt fields.
