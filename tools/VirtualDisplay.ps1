<#
.SYNOPSIS
  Creates / removes / diagnoses the virtual monitor SuperClone extends onto
  (Extend mode), built on the Amyuni "USB Mobile Monitor Indirect Display"
  driver already present in this machine's driver store.

.DESCRIPTION
  Why this driver: it is Microsoft-signed in the DriverStore (no WDK, no
  test-signing, no reboot - unlike our own IddCx scaffold in WindowsDriver/).
  Its known limitation: the adapter tops out at the modes baked into its INF /
  Parameters\Monitors list (max 2560x1440 in practice, no 2456x1600 native),
  so the tablet shows a slightly scaled picture. Only a real IddCx driver of
  ours would advertise the MatePad's native 2456x1600.

  IMPORTANT FINDING (see README "Extend mode"): installing the devnode is NOT
  enough. The Amyuni UMDF driver attaches its monitor only when commanded by
  the vendor's companion tool (`deviceinstaller64.exe enableidd 1`). Without
  that command it loads cleanly (device OK, IddCx adapter visible) but never
  calls monitor-arrival, silently. This script automates everything that CAN
  be automated and tells you exactly when the vendor tool is still required.

.EXAMPLE
  # Run from an ELEVATED PowerShell:
  .\VirtualDisplay.ps1 -Action Add        # create + verify a monitor appeared
  .\VirtualDisplay.ps1 -Action Diagnose   # full state dump for troubleshooting
  .\VirtualDisplay.ps1 -Action Status     # quick check (works unelevated)
  .\VirtualDisplay.ps1 -Action Remove
#>
param(
    [ValidateSet('Add', 'Remove', 'Status', 'Diagnose')]
    [string]$Action = 'Status',
    [int]$Width = 2456,
    [int]$Height = 1600
)

$ErrorActionPreference = 'Stop'
$HardwareId = 'usbmmIdd'

function Assert-Elevated {
    $p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw "This action needs an elevated PowerShell (Run as administrator)."
    }
}

# The devnode is root-enumerated as ROOT\DISPLAY\NNNN, so the hardware id is
# not in the InstanceId - match on the bound driver instead. Never hardcode
# oemNN.inf: the published name changes whenever the store re-numbers.
function Get-AmyuniPublishedInf {
    (pnputil /enum-drivers | Out-String) -split "(?=Published Name)" |
        Where-Object { $_ -match 'usbmmidd\.inf' } |
        ForEach-Object { if ($_ -match 'Published Name:\s*(\S+)') { $Matches[1] } } |
        Select-Object -First 1
}

function Get-VirtualDisplay {
    $inf = Get-AmyuniPublishedInf
    if (-not $inf) { return $null }
    Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -like 'ROOT\DISPLAY\*' -and
        (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_DriverInfPath' `
            -ErrorAction SilentlyContinue).Data -eq $inf
    }
}

Add-Type -AssemblyName System.Windows.Forms
function Get-ScreenSnapshot {
    , @([System.Windows.Forms.Screen]::AllScreens | ForEach-Object {
        "$($_.DeviceName) $($_.Bounds.Width)x$($_.Bounds.Height) at ($($_.Bounds.X),$($_.Bounds.Y))"
    })
}

# The Amyuni INF declares [MyDevice_Install.AddReg] but references it only from
# the WDF service-install section ([usbmmIdd_Install]), where SetupAPI ignores
# AddReg - so the mode list never lands by itself. Write it ourselves, on BOTH
# keys any driver of this vintage might read.
function Set-MonitorModes([string]$instanceId, [int]$w, [int]$h) {
    $suffix = (Get-PnpDeviceProperty -InstanceId $instanceId -KeyName 'DEVPKEY_Device_Driver').Data

    # 1) software key (HKR for a UMDF driver): Control\Class\{GUID}\NNNN
    $monKey = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$suffix\Parameters\Monitors"
    if (-not (Test-Path $monKey)) { New-Item -Path $monKey -Force | Out-Null }
    Set-ItemProperty -Path $monKey -Name '(default)' -Value "$w,$h" -Type String
    $modes = @("$w,$h", '1920,1080', '2560,1440', '1600,900', '1366,768')
    for ($i = 0; $i -lt $modes.Count; $i++) {
        Set-ItemProperty -Path $monKey -Name "$i" -Value $modes[$i] -Type String
    }
    Write-Host "Mode list written to $monKey (default ${w}x${h})" -ForegroundColor Green

    # 2) hardware key (Enum\...\Device Parameters) - belt and braces.
    $hwKey = "HKLM:\SYSTEM\CurrentControlSet\Enum\$instanceId\Device Parameters\Monitors"
    try {
        if (-not (Test-Path $hwKey)) { New-Item -Path $hwKey -Force | Out-Null }
        Set-ItemProperty -Path $hwKey -Name '(default)' -Value "$w,$h" -Type String
        for ($i = 0; $i -lt $modes.Count; $i++) {
            Set-ItemProperty -Path $hwKey -Name "$i" -Value $modes[$i] -Type String
        }
        Write-Host "Mode list mirrored to $hwKey" -ForegroundColor Green
    } catch {
        Write-Warning "Could not write hardware-key mode list: $_"
    }
}

function Test-ControlDevice {
    # The DLL embeds "\Device\UsbmmIddDriver". If that device object existed we
    # could send the attach command ourselves - prove whether it does or not.
    $sig = @'
using System;
using System.Runtime.InteropServices;
public static class DosDevProbe {
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern uint QueryDosDevice(string name, System.Text.StringBuilder sb, int max);
}
'@
    Add-Type -TypeDefinition $sig -ErrorAction SilentlyContinue
    $sb = New-Object System.Text.StringBuilder 1024
    $r = [DosDevProbe]::QueryDosDevice('UsbmmIddDriver', $sb, 1024)
    return $(if ($r -gt 1) { $sb.ToString().Split([char]0)[0] } else { $null })
}

function Enable-WudfTraceLog {
    # The DriverFrameworks-UserMode log is OFF by default on client Windows -
    # which is exactly why the silent non-attach leaves nothing in Event Viewer.
    # Turn it on (elevated only) so the next restart cycle records IddCx errors.
    $log = 'Microsoft-Windows-DriverFrameworks-UserMode/Operational'
    try {
        if (-not (Get-WinEvent -ListLog $log -ErrorAction Stop).IsEnabled) {
            wevtutil sl $log /e:true | Out-Null
            Write-Host "Enabled $log (WUDF/IddCx errors will now be recorded)." -ForegroundColor Green
        }
    } catch { Write-Warning "Could not enable WUDF trace log: $_" }
}

function Show-AttachVerdict {
    param($screensBefore, [switch]$wasRepair)
    Start-Sleep -Seconds 3
    $after = Get-ScreenSnapshot
    Write-Host "`nWindows now reports $($after.Count) display(s):" -ForegroundColor Cyan
    [System.Windows.Forms.Screen]::AllScreens |
        Format-Table DeviceName, Primary, @{n='Bounds'; e={ $_.Bounds }} -AutoSize

    $newScreens = @($after | Where-Object { $screensBefore -notcontains $_ })
    if ($newScreens.Count -gt 0) {
        Write-Host "SUCCESS: new monitor(s) attached:" -ForegroundColor Green
        $newScreens | ForEach-Object { Write-Host "  $_" }
        Write-Host "`nNext: set 'Extend these displays' in Windows Display settings, then run" -ForegroundColor Cyan
        Write-Host "  SuperCloneServer.exe --display auto-virtual" -ForegroundColor Cyan
    } else {
        Write-Host @"

PROBLEM: the adapter did NOT attach a monitor (Screen count unchanged).

DIAGNOSIS: the Amyuni usbmmIdd driver is command-driven. It creates its
monitor ONLY when a user-mode client asks it to via the control device it is
supposed to expose (\Device\UsbmmIddDriver). Nothing in the INF, the registry,
or PnP triggers monitor-arrival automatically - this is by design, so that
SuperDisplay's app controls the display's lifetime.

EXACT NEXT STEPS:
  1. Check the control-device line in '-Action Diagnose' output below/above.
     If it says ABSENT, there is nothing on this machine that can order the
     monitor to appear - no registry value can substitute for the command.
  2. Obtain the vendor tool (free, part of Amyuni's USB Mobile Monitor
     package / shipped with SuperDisplay): deviceinstaller64.exe
  3. From an elevated prompt, next to VirtualDisplay.ps1:
        deviceinstaller64.exe enableidd 1
     Re-run this script with -Action Status afterwards; a third screen must
     now be listed. Then start: SuperCloneServer.exe --display auto-virtual
"@ -ForegroundColor Yellow
    }
}

# devcon-equivalent: create a root-enumerated devnode, then bind the driver.
$setupApi = @'
using System;
using System.Runtime.InteropServices;
public class DevNode {
    const int MAX_CLASS_NAME_LEN = 32;
    const uint DICD_GENERATE_ID = 0x00000001;
    const uint SPDRP_HARDWAREID = 0x00000001;
    const uint DIF_REGISTERDEVICE = 0x00000019;
    const uint INSTALLFLAG_FORCE = 0x00000001;

    [StructLayout(LayoutKind.Sequential)]
    struct SP_DEVINFO_DATA { public int cbSize; public Guid ClassGuid; public uint DevInst; public IntPtr Reserved; }

    [DllImport("setupapi.dll", SetLastError=true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid ClassGuid, IntPtr hwndParent);
    [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)]
    static extern bool SetupDiCreateDeviceInfoW(IntPtr h, string name, ref Guid ClassGuid, string desc, IntPtr hwnd, uint flags, ref SP_DEVINFO_DATA did);
    [DllImport("setupapi.dll", SetLastError=true)]
    static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr h, ref SP_DEVINFO_DATA did, uint prop, byte[] buf, uint size);
    [DllImport("setupapi.dll", SetLastError=true)]
    static extern bool SetupDiCallClassInstaller(uint fn, IntPtr h, ref SP_DEVINFO_DATA did);
    [DllImport("setupapi.dll", SetLastError=true)]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr h);
    [DllImport("newdev.dll", SetLastError=true, CharSet=CharSet.Unicode)]
    static extern bool UpdateDriverForPlugAndPlayDevicesW(IntPtr hwnd, string hwid, string inf, uint flags, out bool reboot);

    public static string Create(string hardwareId, string infPath) {
        Guid display = new Guid("4D36E968-E325-11CE-BFC1-08002BE10318");
        IntPtr set = SetupDiCreateDeviceInfoList(ref display, IntPtr.Zero);
        if (set == (IntPtr)(-1)) return "SetupDiCreateDeviceInfoList failed " + Marshal.GetLastWin32Error();
        try {
            SP_DEVINFO_DATA did = new SP_DEVINFO_DATA();
            did.cbSize = Marshal.SizeOf(typeof(SP_DEVINFO_DATA));
            if (!SetupDiCreateDeviceInfoW(set, "Display", ref display, null, IntPtr.Zero, DICD_GENERATE_ID, ref did))
                return "SetupDiCreateDeviceInfo failed " + Marshal.GetLastWin32Error();

            // REG_MULTI_SZ: hardware id + double null terminator
            byte[] buf = System.Text.Encoding.Unicode.GetBytes(hardwareId + "\0\0");
            if (!SetupDiSetDeviceRegistryPropertyW(set, ref did, SPDRP_HARDWAREID, buf, (uint)buf.Length))
                return "SetupDiSetDeviceRegistryProperty failed " + Marshal.GetLastWin32Error();

            if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, ref did))
                return "DIF_REGISTERDEVICE failed " + Marshal.GetLastWin32Error();

            bool reboot;
            if (!UpdateDriverForPlugAndPlayDevicesW(IntPtr.Zero, hardwareId, infPath, INSTALLFLAG_FORCE, out reboot))
                return "UpdateDriverForPlugAndPlayDevices failed " + Marshal.GetLastWin32Error();

            return "OK" + (reboot ? " (reboot suggested)" : "");
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@

function Show-Screens {
    Write-Host "`nCurrent Windows displays:"
    [System.Windows.Forms.Screen]::AllScreens |
        Format-Table DeviceName, Primary, @{n='Bounds'; e={ $_.Bounds }} -AutoSize
}

switch ($Action) {

    'Status' {
        $dev = Get-VirtualDisplay
        if ($dev) {
            Write-Host "Virtual display adapter present:" -ForegroundColor Green
            $dev | Format-Table Status, FriendlyName, InstanceId -AutoSize
            foreach ($d in $dev) {
                $prob = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_ProblemCode' -ErrorAction SilentlyContinue).Data
                $hasMonitor = @(Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_Children' -ErrorAction SilentlyContinue).Data
                if ($prob) { Write-Host "  ProblemCode: $prob" -ForegroundColor Yellow }
                else       { Write-Host "  ProblemCode: 0 (started)" }
                Write-Host ("  Monitor children: " + $(if ($hasMonitor) { $hasMonitor -join ', ' } else { 'NONE - adapter loaded but no monitor attached' }))
            }
            Write-Host ""
            $ctrl = Test-ControlDevice
            if ($ctrl) { Write-Host "Control device \\.\UsbmmIddDriver -> $ctrl (attach command possible)" -ForegroundColor Green }
            else       { Write-Host "Control device \\.\UsbmmIddDriver -> ABSENT (driver will not accept an attach command)" -ForegroundColor Yellow }
            Write-Host "Vendor fix: deviceinstaller64.exe enableidd 1  (elevated)" -ForegroundColor Yellow
        } else {
            Write-Host "No SuperClone virtual display installed." -ForegroundColor Yellow
        }
        Show-Screens
    }

    'Diagnose' {
        Write-Host "================ SuperClone virtual-display diagnostics ================" -ForegroundColor Cyan

        Write-Host "`n--- 1. PnP devnode ---"
        $dev = Get-VirtualDisplay
        $publishedInf = Get-AmyuniPublishedInf
        Write-Host "Published INF in store: $(if ($publishedInf) { $publishedInf } else { 'NOT FOUND (usbmmidd.inf missing from driver store!)' })"
        if ($dev) {
            $dev | Format-Table Status, Problem, FriendlyName, InstanceId -AutoSize
            foreach ($d in $dev) {
                foreach ($k in 'DEVPKEY_Device_ProblemCode', 'DEVPKEY_Device_ProblemStatus',
                               'DEVPKEY_Device_DriverVersion', 'DEVPKEY_Device_HasProblem') {
                    $v = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName $k -ErrorAction SilentlyContinue)
                    if ($v) { Write-Host ("  {0} = {1}" -f ($k -replace 'DEVPKEY_Device_', ''), $v.Data) }
                }
            }
        } else {
            Write-Host "No ROOT\DISPLAY devnode bound to usbmmidd.inf." -ForegroundColor Yellow
        }

        Write-Host "`n--- 2. Driver files & kernel filter ---"
        Get-Item "$env:WINDIR\System32\drivers\UMDF\usbmmIdd.dll" -ErrorAction SilentlyContinue |
            Format-Table FullName, Length, LastWriteTime -AutoSize
        Get-CimInstance Win32_SystemDriver -Filter "Name='IndirectKmd' OR Name='WUDFRd'" |
            Format-Table Name, State, StartMode -AutoSize

        Write-Host "--- 3. WUDF extension chain (INF wants IddCx0102) ---"
        foreach ($svc in 'usbmmIdd', 'IddCx0102') {
            $p = Get-ItemProperty "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\WUDF\Services\$svc" -ErrorAction SilentlyContinue
            if ($p) { Write-Host ("  {0,-12} ImagePath={1}  WdfExtensions={2}" -f $svc, $p.ImagePath, ($p.WdfExtensions -join ',')) }
            else    { Write-Host ("  {0,-12} NOT REGISTERED" -f $svc) -ForegroundColor Yellow }
        }

        Write-Host "--- 4. Mode lists (class key + hardware key) ---"
        if ($dev) {
            foreach ($d in $dev) {
                $suffix = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_Driver' -ErrorAction SilentlyContinue).Data
                foreach ($key in "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$suffix\Parameters\Monitors",
                                 "HKLM:\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters\Monitors") {
                    if (Test-Path $key) {
                        Write-Host "  ${key}:"
                        $props = (Get-ItemProperty $key)
                        $props.PSObject.Properties | Where-Object { $_.Name -notlike 'PS*' } |
                            ForEach-Object { Write-Host ("    {0} = {1}" -f $_.Name, $_.Value) }
                    } else {
                        Write-Host "  ${key}: MISSING" -ForegroundColor Yellow
                    }
                }
            }
        }

        Write-Host "--- 5. Control device probe ---"
        $ctrl = Test-ControlDevice
        Write-Host ("\\.\UsbmmIddDriver -> " + $(if ($ctrl) { "exists ($ctrl)" } else { "ABSENT - the driver exposes no way to command a monitor attach" }))
        Write-Host ("\\.\Device\UsbmmIddDriver probe relies on the same namespace entry.")

        Write-Host "--- 6. WUDF host processes ---"
        Get-Process WUDFHost -ErrorAction SilentlyContinue | Format-Table Id, StartTime -AutoSize

        Write-Host "--- 7. WUDF diagnostic info on devnode ---"
        if ($dev) {
            foreach ($d in $dev) {
                $diag = Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters\WUDFDiagnosticInfo" -ErrorAction SilentlyContinue
                if ($diag) { $diag | Format-List HostPid, LifetimeID, RetrievalMode, RwTransferMode, IoctlTransferMode }
            }
        }

        Write-Host "--- 8. Recent WUDF/PnP events ---"
        $events = @()
        try { $events += Get-WinEvent -LogName 'Microsoft-Windows-DriverFrameworks-UserMode/Operational' -MaxEvents 50 -ErrorAction Stop } catch {}
        try { $events += Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=(Get-Date).AddDays(-2)} -MaxEvents 300 -ErrorAction Stop |
              Where-Object { $_.Message -match 'usbmm|IndirectKmd|WUDF' } } catch {}
        if ($events) { $events | Select-Object -First 10 TimeCreated, Id, Message | Format-List }
        else {
            Write-Host "  No events found. NOTE: Microsoft-Windows-DriverFrameworks-UserMode/Operational"
            Write-Host "  is DISABLED by default - that is why failures are silent. Re-run as admin;"
            Write-Host "  -Action Add / Diagnose enables it via wevtutil for future cycles."
        }

        Show-Screens
        Write-Host "=========================== end diagnostics ===========================" -ForegroundColor Cyan
    }

    'Add' {
        Assert-Elevated
        Enable-WudfTraceLog
        $before = Get-ScreenSnapshot

        # If the devnode already exists (e.g. a previous run created it but the
        # mode list was missing), repair it in place instead of bailing out.
        $existing = Get-VirtualDisplay
        if ($existing) {
            Write-Host "Adapter already present - repairing mode list and restarting the devnode." -ForegroundColor Yellow
            Set-MonitorModes $existing.InstanceId $Width $Height
            Get-PnpDevice -InstanceId $existing.InstanceId | Disable-PnpDevice -Confirm:$false -ErrorAction SilentlyContinue
            Start-Sleep -Seconds 2
            Get-PnpDevice -InstanceId $existing.InstanceId | Enable-PnpDevice -Confirm:$false -ErrorAction SilentlyContinue
            Show-AttachVerdict -screensBefore $before -wasRepair
            break
        }

        # Resolve the published INF for the Amyuni adapter.
        $inf = Get-AmyuniPublishedInf
        if (-not $inf) { throw "usbmmidd.inf is not in the driver store." }
        $infPath = Join-Path $env:WINDIR "INF\$inf"
        Write-Host "Using $infPath"

        Write-Host "Requesting mode ${Width}x${Height} for the virtual adapter."

        Add-Type -TypeDefinition $setupApi -ErrorAction SilentlyContinue
        $result = [DevNode]::Create($HardwareId, $infPath)
        if ($result -notlike 'OK*') { throw $result }
        Start-Sleep -Seconds 3

        $dev = Get-VirtualDisplay
        if (-not $dev) { throw "Device did not appear after install." }
        Write-Host "Created: $($dev.FriendlyName) ($($dev.InstanceId))" -ForegroundColor Green

        Set-MonitorModes $dev.InstanceId $Width $Height

        # Restart so the driver re-reads the mode list and gets its chance to
        # attach a monitor.
        Get-PnpDevice -InstanceId $dev.InstanceId | Disable-PnpDevice -Confirm:$false -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 2
        Get-PnpDevice -InstanceId $dev.InstanceId | Enable-PnpDevice -Confirm:$false -ErrorAction SilentlyContinue

        Show-AttachVerdict -screensBefore $before
    }

    'Remove' {
        Assert-Elevated
        $dev = Get-VirtualDisplay
        if (-not $dev) { Write-Host "Nothing to remove." -ForegroundColor Yellow; break }
        $dev | ForEach-Object {
            pnputil /remove-device $_.InstanceId
            Write-Host "Removed $($_.InstanceId)" -ForegroundColor Green
        }
    }
}
