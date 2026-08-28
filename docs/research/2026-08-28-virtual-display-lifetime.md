# Why the virtual display outlives SuperCloneServer.exe

Read-only investigation. No source file was changed; no device or driver was installed, uninstalled, enabled, or disabled. Everything below is either a direct file:line citation or explicitly marked as inference.

## 1. What was measured

With `SuperCloneServer.exe` **not running** (confirmed: `Get-Process SuperCloneServer` returned nothing), on 2026-08-28:

```
Get-PnpDevice -Class Display
InstanceId                                                     Status FriendlyName
----------                                                     ------ ------------
ROOT\DISPLAY\0001                                              OK     Screen Clone Huawei MatePad 11.5 Virtual Display
PCI\VEN_8086&DEV_191B...                                       OK     Intel(R) HD Graphics 530
PCI\VEN_10DE&DEV_1BB8...                                       Error  NVIDIA Quadro P3000
```

`ROOT\DISPLAY\0001` is bound to `oem159.inf`, whose `pnputil /enum-drivers` entry shows `Original Name: screencloneidd.inf`, `Provider Name: Screen Clone Project` — our own driver, not one of the three foreign ones already removed.

This isn't just a Device Manager artifact — it is live in the OS display topology. `[System.Windows.Forms.Screen]::AllScreens` (unrelated to the app) lists **three** monitors, including `\\.\DISPLAY8` at `(-2456,0) 982x640` — the virtual panel, positioned to the left of the two physical ones. So the "third monitor in Display settings" Omar sees is this screen, fully live, with the server closed.

Also observed, not asked for but relevant to §3: `pnputil /enum-drivers` currently lists **five** stale published copies of `screencloneidd.inf` (`oem44`, `oem62`, `oem157`, `oem158`, `oem159`) left in the driver store from repeated dev install cycles — only `oem159` is bound to the live devnode. This is a pre-existing footgun for any option that re-installs the package repeatedly (see §3, Option A).

## 2. Where the monitor actually comes from

**The adapter is created on every device power-up, not on every app launch.** `ScreenCloneDeviceD0Entry` (`WindowsDriver/Driver.cpp:86-99`) is the WDF `EvtDeviceD0Entry` callback — it fires whenever PnP powers the devnode on (boot, driver reload, waking from sleep, `Enable-PnpDevice`), and calls `wrapper->Context->InitializeAdapter()` unconditionally. `InitializeAdapter()` (`WindowsDriver/Device.cpp:80-120`) guards only against double-init (`if (m_adapter != nullptr) return;`, line 82-85) and otherwise always calls `IddCxAdapterInitAsync` (line 113). None of this has any dependency on `SuperCloneServer.exe` — it is pure PnP/driver lifecycle.

**The monitor arrives exactly once, unconditionally, right after adapter init — and never departs.**

```cpp
// WindowsDriver/Device.cpp:176-187
NTSTATUS ScreenCloneAdapterInitFinished(
    IDDCX_ADAPTER adapter,
    const IDARG_IN_ADAPTER_INIT_FINISHED* inArgs)
{
    auto* wrapper = WdfObjectGet_ScreenCloneDeviceContextWrapper(adapter);
    if (NT_SUCCESS(inArgs->AdapterInitStatus) && wrapper != nullptr && wrapper->Context != nullptr)
    {
        wrapper->Context->CreateMonitor(0);
    }
    return STATUS_SUCCESS;
}
```

`CreateMonitor` (`WindowsDriver/Device.cpp:122-173`) is called from exactly one place — the callback above — and its tail is:

```cpp
// WindowsDriver/Device.cpp:167-172
IDARG_OUT_MONITORARRIVAL arrivalOut{};
status = IddCxMonitorArrival(createOut.MonitorObject, &arrivalOut);
if (!NT_SUCCESS(status))
{
    WdfObjectDelete(createOut.MonitorObject);
}
```

`IddCxMonitorArrival` is called exactly once in the entire driver (confirmed by grep across `WindowsDriver/` — one hit, this one). **`IddCxMonitorDeparture` has zero hits anywhere in the driver.** There is no code path, stub, or dead branch for tearing a monitor down — not "unused," genuinely absent. So: every time the devnode powers on (every boot, in practice), the driver unconditionally arrives one monitor and never lets it go until the devnode itself is removed or disabled. This fully explains the observed persistence across app-close and reboot.

One thing that does **not** control Display-settings visibility, despite looking session-like: `IndirectMonitorContext::AssignSwapChain` / `UnassignSwapChain` (`WindowsDriver/SwapChainProcessor.cpp:172-195`). These fire per render session (when the OS/GPU assigns or revokes a swap chain to the monitor — e.g., whenever no consumer is actively drawing to it) and only tear down the `SwapChainProcessor` thread (`UnassignSwapChain`, line 192-195: `m_processor.reset();`). They never touch `IddCxMonitorArrival`/`Departure`. This is why the monitor stays listed in Display settings (just black/idle) with the server closed — swap-chain assignment and monitor arrival are two independent lifecycles in this driver, and only the latter controls OS-visible presence.

## 3. Whether the adapter and the monitor can be separated

Yes — and this is not a repurposing, it's IddCx's actual intended shape. The API explicitly splits "adapter" (the virtual card, arrives once, normally lives for the device's whole PnP lifetime) from "monitor" (the sink attached to it, meant to arrive/depart independently — Microsoft's own `IddSampleDriver` drives arrival/departure from a client IOCTL to model exactly a plug/unplug event). Nothing in IddCx forbids either shape described below; the choice is purely about engineering and UX cost, not an API limitation.

**Option A — install/uninstall the whole devnode (and driver-store package) around the app's lifetime.**
This is what `tools/InstallDriver.ps1` already does manually (`-Action Install` / `-Action Uninstall`), and it is ordinary PnP, unrelated to IddCx specifically.
- Both directions require admin: `Assert-Elevated` (`tools/InstallDriver.ps1:31-40`) re-launches itself via `Start-Process powershell -Verb RunAs` if not elevated. `SuperCloneServer.exe` has no manifest requesting elevation (no `requestedExecutionLevel` found anywhere under `WindowsServer/`) — it runs as standard user. So doing this from inside the app means a UAC prompt on every clean start **and** every clean stop, or shipping a separate always-elevated helper/service.
- Doesn't fix crashes: an exit-triggered uninstall only runs on the clean-exit path. A Task Manager kill, crash, or power loss leaves the devnode exactly as observed today — which is the most likely explanation for the state actually measured in §1 (inference: I have no shutdown log to confirm this was the specific cause here, but the mechanism matches).
- Not instant: `Install`'s own polling loop waits up to 15 seconds for the monitor to appear (`tools/InstallDriver.ps1:144`) — a real, user-visible topology event, just moved from "app closes" to "app opens," which is the same class of disruption Omar is trying to eliminate.
- Grows the driver store: `pnputil /add-driver` stages a new `oemNN.inf` copy each time (already 5 stale copies observed live, §1); `Uninstall` only removes the devnode, not the staged package (`tools/InstallDriver.ps1:177-181` — no `pnputil /delete-driver`). Repeating this every app run needs extra cleanup work that doesn't exist yet.

**Option B — keep the adapter installed permanently; make the monitor arrive/depart with the tablet session.**
This is the shape IddCx's own arrival/departure pair is built for, but the current driver implements only half of it, and today there is **no channel at all** between the PC and the driver to trigger the other half:
- No custom I/O surface exists. Grep across `WindowsDriver/` for `EvtIoDeviceControl`, any `IOCTL_`, `WdfIoQueueCreate`, or a registered device interface returns nothing. The driver exposes only the stock IddCx callbacks (`WindowsDriver/Driver.h:119-125`) — nothing a user-mode client can open and signal today.
- Departure logic doesn't exist to wire up — it would need to be written: call `IddCxMonitorDeparture`, then `WdfObjectDelete` the monitor object, symmetric to `CreateMonitor`'s arrival path but net-new code.
- Re-arrival needs to work more than once — `CreateMonitor` is presently keyed to fire exactly once, from `ScreenCloneAdapterInitFinished`. Supporting repeated depart/arrive cycles across one adapter's lifetime (one tablet session after another) is a normal IddCx pattern in principle, but is completely unexercised in this codebase and would need real testing on this specific IddCx version (~1.4, per the comment at `WindowsDriver/Driver.h:31-33` — Windows 10 19045 host).
- A session signal has to originate somewhere on the PC and reach the driver via a new IOCTL/device-interface, plus a small client in `SuperCloneServer.exe` (or a helper) to call it. **I could not determine what should fire this signal**: how a tablet session's start/end is represented on the PC side lives in `WindowsServer/Reverse*`, `MirrorState.h`, `Protocol.*`, and `AndroidClient/`, which are explicitly off-limits for this investigation (owned by `docs/superpowers/specs/2026-08-28-reverse-mode-state-design.md`, being implemented by other agents right now). That determination — and therefore the exact trigger point — needs to be made with whoever owns that spec, ideally reusing whatever "session active" signal it already defines rather than inventing a second one.

Net: Option B is a real, multi-part feature (new driver-side departure + re-arm logic, a new IOCTL/device-interface, and a server-side hook whose trigger I couldn't investigate under this task's constraints) — not a small change, and not something to promise as a quick fix.

**Option C — disable/enable the existing devnode instead of adding/removing it (mentioned, not favored).**
This is the pattern `tools/VirtualDisplay.ps1` already uses for the (already-removed) Amyuni driver's repair path (`Disable-PnpDevice` / `Enable-PnpDevice`, lines 353-355 and 381-383) — also admin-gated (its own `Assert-Elevated`, lines 39-44) and a few seconds slower each time, so it inherits Option A's UAC-prompt problem while only avoiding the driver-store growth. Not meaningfully better than A for Omar's actual complaint.

## 4. How the server currently finds the display, and what would (and wouldn't) break

`CaptureManager::FindVirtualDisplayIndex` (`WindowsServer/CaptureManager.cpp:106-138`) and `RestoreVirtualNativeMode` (`WindowsServer/CaptureManager.cpp:140-203`) both enumerate DXGI outputs and only consider ones where `desc.AttachedToDesktop` is true (lines 126 and 158 respectively). If the monitor isn't arrived, both simply return `-1` / `false` — no crash, no exception, just "not found." This is already exactly the state that exists today when the server starts before the (foreign, now-removed) adapter had attached its monitor, or after a topology change.

Better still, the server already has retry/recovery logic built around exactly this uncertainty, for unrelated reasons (topology changes when Omar plugs in an external monitor):
- Startup: with `--display auto-virtual`, `WindowsServer/Main.cpp:290-324` retries `FindVirtualDisplayIndex` for up to 30 seconds, printing "no virtual display present — waiting..." and falling back to the primary display if the window expires (line 311-322).
- Runtime recovery: `WindowsServer/Main.cpp:940-969` re-resolves the display index from scratch on every hot-plug/recovery pass, including a fallback from a named physical display back to `auto-virtual` if that physical display "disappeared" (lines 952-959).

So if Option B were built, the consumer side would need **no rework** — it already tolerates the virtual display being absent at any point, including between runs and (per the recovery pass) during a run. This existing tolerance is a genuine point in Option B's favor: the risky, unbuilt part is entirely on the driver/signal side (§3), not here.

## 5. What signals a session, today

Nothing does. To restate precisely: the driver has no IOCTL, no device interface, and no other I/O surface beyond the stock IddCx adapter/monitor callbacks (confirmed by grep, §3). `SuperCloneServer.exe` never touches driver installation or state at runtime — the only installer is the manual, elevated `tools/InstallDriver.ps1` (its own docstring: "ELEVATED PowerShell... after the reboot: install + create the display"). There is currently no concept, anywhere in code I was permitted to read, of "a tablet is connected" reaching the driver. Building that channel is real work, scoped concretely in §3 Option B, and its trigger point depends on the in-flight reverse-mode session design I was told not to read.

## Recommendation

Keep the adapter/devnode installed permanently and, as a follow-up feature, build session-driven monitor arrival/departure (Option B) rather than installing/removing the driver around the app's lifetime (Option A). It matches how IddCx's own arrival/departure API is meant to be used, needs no UAC prompt during normal operation (unlike any option touching `pnputil`), and the capture side is already built to tolerate the monitor coming and going. It is not a small change: it needs new driver-side departure and repeat-arrival logic (currently absent, not just unused) and a new IOCTL/device-interface plus a server-side trigger, whose right hook point should be decided together with whoever owns the reverse-mode session design, since that work is already defining what "a tablet session" means on the PC side.

**Confidence: high** that this correctly explains the current persistence (grounded directly in the arrival/no-departure code and the live measurement). **Medium** on the Option B cost estimate specifically, since I was blocked from reading the session/reverse-mode code that would pin down the exact trigger and its true size.
