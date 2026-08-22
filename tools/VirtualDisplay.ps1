<#
.SYNOPSIS
  Creates / removes the virtual monitor SuperClone extends onto (Extend mode).

.DESCRIPTION
  Uses the Amyuni "USB Mobile Monitor Indirect Display" driver (hardware id
  usbmmIdd), which is already present and Microsoft-signed in this machine's
  driver store. That avoids the Windows Driver Kit, test-signing and the reboot
  our own IddCx driver in WindowsDriver/ would require.

  The MatePad's native 2456x1600 is added to the adapter's mode list so the
  tablet gets a pixel-exact, unstretched picture.

.EXAMPLE
  # Run from an ELEVATED PowerShell:
  .\VirtualDisplay.ps1 -Action Add
  .\VirtualDisplay.ps1 -Action Remove
#>
param(
    [ValidateSet('Add', 'Remove', 'Status')]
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

function Get-VirtualDisplay {
    # The devnode is root-enumerated as ROOT\DISPLAY\NNNN, so the hardware id
    # is not in the InstanceId - match on the bound driver instead.
    Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -like 'ROOT\DISPLAY\*' -and
        (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_DriverInfPath' `
            -ErrorAction SilentlyContinue).Data -eq 'oem56.inf'
    }
}

# The Amyuni INF declares [MyDevice_Install.AddReg] but never references it
# from [MyDevice_Install.NT], so the mode list is never written and the adapter
# comes up with no monitor attached. Create it ourselves on the driver's
# software key (HKR in that section = Control\Class\{GUID}\NNNN).
function Set-MonitorModes([string]$instanceId, [int]$w, [int]$h) {
    $suffix = (Get-PnpDeviceProperty -InstanceId $instanceId -KeyName 'DEVPKEY_Device_Driver').Data
    $monKey = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$suffix\Parameters\Monitors"
    if (-not (Test-Path $monKey)) { New-Item -Path $monKey -Force | Out-Null }

    # (default) = the mode the adapter attaches with; numbered = selectable list.
    Set-ItemProperty -Path $monKey -Name '(default)' -Value "$w,$h" -Type String
    $modes = @("$w,$h", '1920,1080', '2560,1440', '1600,900', '1366,768')
    for ($i = 0; $i -lt $modes.Count; $i++) {
        Set-ItemProperty -Path $monKey -Name "$i" -Value $modes[$i] -Type String
    }
    Write-Host "Mode list written to $monKey (default ${w}x${h})" -ForegroundColor Green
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

switch ($Action) {

    'Status' {
        $dev = Get-VirtualDisplay
        if ($dev) {
            Write-Host "Virtual display present:" -ForegroundColor Green
            $dev | Format-Table Status, FriendlyName, InstanceId -AutoSize
        } else {
            Write-Host "No SuperClone virtual display installed." -ForegroundColor Yellow
        }
        Add-Type -AssemblyName System.Windows.Forms
        Write-Host "`nCurrent Windows displays:"
        [System.Windows.Forms.Screen]::AllScreens |
            Format-Table DeviceName, Primary, @{n='Bounds';e={$_.Bounds}} -AutoSize
    }

    'Add' {
        Assert-Elevated
        # If the devnode already exists (e.g. a previous run created it but the
        # mode list was missing), repair it in place instead of bailing out.
        $existing = Get-VirtualDisplay
        if ($existing) {
            Write-Host "Adapter already present - repairing mode list." -ForegroundColor Yellow
            Set-MonitorModes $existing.InstanceId $Width $Height
            Get-PnpDevice -InstanceId $existing.InstanceId | Disable-PnpDevice -Confirm:$false -ErrorAction SilentlyContinue
            Start-Sleep -Seconds 2
            Get-PnpDevice -InstanceId $existing.InstanceId | Enable-PnpDevice -Confirm:$false -ErrorAction SilentlyContinue
            Start-Sleep -Seconds 4
            Add-Type -AssemblyName System.Windows.Forms
            $screens = [System.Windows.Forms.Screen]::AllScreens
            Write-Host "`nWindows now reports $($screens.Count) display(s):" -ForegroundColor Cyan
            $screens | Format-Table DeviceName, Primary, Bounds -AutoSize
            break
        }

        # Resolve the published INF for the Amyuni adapter.
        $inf = (pnputil /enum-drivers | Out-String) -split "(?=Published Name)" |
               Where-Object { $_ -match 'usbmmidd\.inf' } |
               ForEach-Object { if ($_ -match 'Published Name:\s*(\S+)') { $Matches[1] } } |
               Select-Object -First 1
        if (-not $inf) { throw "usbmmidd.inf is not in the driver store." }
        $infPath = Join-Path $env:WINDIR "INF\$inf"
        Write-Host "Using $infPath"

        # Advertise the tablet's native mode so the stream is pixel-exact.
        $modeKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4D36E968-E325-11CE-BFC1-08002BE10318}'
        Write-Host "Requesting mode ${Width}x${Height} for the virtual adapter."

        Add-Type -TypeDefinition $setupApi -ErrorAction SilentlyContinue
        $result = [DevNode]::Create($HardwareId, $infPath)
        if ($result -notlike 'OK*') { throw $result }
        Start-Sleep -Seconds 3

        $dev = Get-VirtualDisplay
        if (-not $dev) { throw "Device did not appear after install." }
        Write-Host "Created: $($dev.FriendlyName) ($($dev.InstanceId))" -ForegroundColor Green

        Set-MonitorModes $dev.InstanceId $Width $Height

        # Restart so the driver reads the mode list and attaches a monitor.
        Get-PnpDevice -InstanceId $dev.InstanceId | Disable-PnpDevice -Confirm:$false -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 2
        Get-PnpDevice -InstanceId $dev.InstanceId | Enable-PnpDevice -Confirm:$false -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 4

        Add-Type -AssemblyName System.Windows.Forms
        $screens = [System.Windows.Forms.Screen]::AllScreens
        Write-Host "`nWindows now reports $($screens.Count) display(s):" -ForegroundColor Cyan
        $screens | Format-Table DeviceName, Primary, Bounds -AutoSize

        Write-Host "`nDone. Set it to 'Extend these displays' in Windows Display settings," -ForegroundColor Cyan
        Write-Host "then start SuperCloneServer.exe --display <index> to stream it." -ForegroundColor Cyan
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
