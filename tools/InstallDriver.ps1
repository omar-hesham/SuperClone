<#
.SYNOPSIS
  Installs the SuperClone IddCx virtual display driver (Extend mode, native 2456x1600).

.DESCRIPTION
  Unlike tools/VirtualDisplay.ps1 (which drives the third-party Amyuni adapter and
  cannot attach a monitor without the vendor's tool), this installs OUR driver, so
  the tablet gets its true native resolution.

  Requires test-signing, because the package is self-signed rather than
  WHQL-signed. Secure Boot is already off on this machine, so no firmware change
  is needed - but enabling test-signing DOES need a reboot and puts a "Test Mode"
  watermark in the desktop corner.

.EXAMPLE
  # ELEVATED PowerShell:
  .\InstallDriver.ps1 -Action Prepare   # test-signing on + trust the cert  -> then REBOOT
  .\InstallDriver.ps1 -Action Install   # after the reboot: install + create the display
  .\InstallDriver.ps1 -Action Status
  .\InstallDriver.ps1 -Action Uninstall
#>
param([ValidateSet('Prepare','Install','Reset','Status','Uninstall')][string]$Action = 'Status')

$ErrorActionPreference = 'Stop'
$root    = Split-Path $PSScriptRoot -Parent
$pkgDir  = Join-Path $root 'WindowsDriver\x64\Debug\ScreenCloneIdd'
$infPath = Join-Path $pkgDir 'ScreenCloneIdd.inf'
$certPath= Join-Path $root 'WindowsDriver\x64\Debug\ScreenCloneIdd.cer'
$HardwareId = 'Root\ScreenCloneIdd'

function Assert-Elevated {
    $p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if ($p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { return }
    # Re-launch ourselves elevated rather than making the user find an admin
    # prompt; -NoExit keeps the window open so the output stays readable.
    Write-Host "Not elevated - requesting administrator rights..." -ForegroundColor Yellow
    Start-Process powershell -Verb RunAs -ArgumentList @(
        '-ExecutionPolicy','Bypass','-NoExit','-File', $PSCommandPath, '-Action', $Action)
    exit
}
function Test-TestSigning {
    ((bcdedit /enum '{current}' | Out-String) -match 'testsigning\s+Yes')
}
function Get-OurDevice {
    # Match on the bound INF, not the friendly name: a devnode that has not
    # finished installing still reports a generic name.
    Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -like 'ROOT\DISPLAY\*' -and
        (Get-OurPublishedInf) -contains
        (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_DriverInfPath' `
            -ErrorAction SilentlyContinue).Data
    }
}

function Get-OurPublishedInf {
    # Rebuilding restages the package under a NEW oemNN name while the old one
    # stays in the store, so devnodes can be bound to any of them. Return them
    # ALL - matching only the first found zero devices to clean up.
    , @((pnputil /enum-drivers | Out-String) -split "(?=Published Name)" |
        Where-Object { $_ -match 'screencloneidd\.inf' } |
        ForEach-Object { if ($_ -match 'Published Name:\s*(\S+)') { $Matches[1] } })
}

switch ($Action) {
  'Status' {
    "Package present : $(Test-Path $infPath)"
    "Test-signing on : $(Test-TestSigning)"
    $d = Get-OurDevice
    if ($d) { "Device          : $($d.Status) - $($d.FriendlyName)" } else { "Device          : not installed" }
    Add-Type -AssemblyName System.Windows.Forms
    "Displays        : $([System.Windows.Forms.Screen]::AllScreens.Count)"
    [System.Windows.Forms.Screen]::AllScreens | Format-Table DeviceName, Primary, Bounds -AutoSize
  }

  'Prepare' {
    Assert-Elevated
    if (-not (Test-Path $certPath)) { throw "Test certificate missing: $certPath (build the driver first)" }
    # Trust our self-signed test cert so Windows will load the package.
    certutil -addstore -f Root $certPath | Out-Null
    certutil -addstore -f TrustedPublisher $certPath | Out-Null
    Write-Host "Test certificate trusted (Root + TrustedPublisher)." -ForegroundColor Green
    $out = bcdedit /set testsigning on 2>&1 | Out-String
    Write-Host $out.Trim()
    # Read it straight back: a silent failure here is why the first attempt
    # looked fine but the driver was still refused after a reboot.
    if (Test-TestSigning) {
        Write-Host "VERIFIED: test-signing is now ON." -ForegroundColor Green
        Write-Host "`nREBOOT NOW, then run:  .\InstallDriver.ps1 -Action Install" -ForegroundColor Cyan
    } else {
        Write-Host "FAILED: test-signing is still OFF after the command above." -ForegroundColor Red
        Write-Host "If it says the value is protected by Secure Boot policy, Secure Boot is on." -ForegroundColor Yellow
    }
    Write-Host "`nPress Enter to close..." -ForegroundColor DarkGray; [void](Read-Host)
  }

  'Install' {
    Assert-Elevated
    if (-not (Test-TestSigning)) { throw "Test-signing is still off. Run -Action Prepare and reboot first." }
    if (-not (Test-Path $infPath)) { throw "Driver package missing: $infPath" }

    Add-Type -AssemblyName System.Windows.Forms

    # ONE virtual display, always. Every previous run left its own devnode
    # behind, which is how a 2-monitor desk ended up showing six.
    $stale = @(Get-OurDevice)
    if ($stale.Count -gt 0) {
        Write-Host "Removing $($stale.Count) existing SuperClone display(s) first..." -ForegroundColor Yellow
        $stale | ForEach-Object { pnputil /remove-device $_.InstanceId | Out-Null }
        Start-Sleep -Seconds 3
    }

    $before = [System.Windows.Forms.Screen]::AllScreens.Count
    pnputil /add-driver $infPath /install
    # Root-enumerated devnode, same SetupAPI dance devcon does.
    $src = @'
using System; using System.Runtime.InteropServices;
public class DevNode {
  [StructLayout(LayoutKind.Sequential)] struct SP_DEVINFO_DATA { public int cbSize; public Guid ClassGuid; public uint DevInst; public IntPtr Reserved; }
  [DllImport("setupapi.dll", SetLastError=true)] static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid g, IntPtr h);
  [DllImport("setupapi.dll", SetLastError=true, CharSet=CharSet.Unicode)] static extern bool SetupDiCreateDeviceInfoW(IntPtr h, string n, ref Guid g, string d, IntPtr w, uint f, ref SP_DEVINFO_DATA i);
  [DllImport("setupapi.dll", SetLastError=true)] static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr h, ref SP_DEVINFO_DATA i, uint p, byte[] b, uint s);
  [DllImport("setupapi.dll", SetLastError=true)] static extern bool SetupDiCallClassInstaller(uint f, IntPtr h, ref SP_DEVINFO_DATA i);
  [DllImport("setupapi.dll", SetLastError=true)] static extern bool SetupDiDestroyDeviceInfoList(IntPtr h);
  [DllImport("newdev.dll", SetLastError=true, CharSet=CharSet.Unicode)] static extern bool UpdateDriverForPlugAndPlayDevicesW(IntPtr w, string hw, string inf, uint f, out bool rb);
  public static string Create(string hwid, string inf) {
    Guid disp = new Guid("4D36E968-E325-11CE-BFC1-08002BE10318");
    IntPtr set = SetupDiCreateDeviceInfoList(ref disp, IntPtr.Zero);
    if (set == (IntPtr)(-1)) return "InfoList failed " + Marshal.GetLastWin32Error();
    try {
      var d = new SP_DEVINFO_DATA(); d.cbSize = Marshal.SizeOf(typeof(SP_DEVINFO_DATA));
      if (!SetupDiCreateDeviceInfoW(set, "Display", ref disp, null, IntPtr.Zero, 1, ref d)) return "CreateDeviceInfo failed " + Marshal.GetLastWin32Error();
      byte[] b = System.Text.Encoding.Unicode.GetBytes(hwid + "\0\0");
      if (!SetupDiSetDeviceRegistryPropertyW(set, ref d, 1, b, (uint)b.Length)) return "SetHardwareId failed " + Marshal.GetLastWin32Error();
      if (!SetupDiCallClassInstaller(0x19, set, ref d)) return "RegisterDevice failed " + Marshal.GetLastWin32Error();
      bool rb; if (!UpdateDriverForPlugAndPlayDevicesW(IntPtr.Zero, hwid, inf, 1, out rb)) return "UpdateDriver failed " + Marshal.GetLastWin32Error();
      return "OK";
    } finally { SetupDiDestroyDeviceInfoList(set); }
  }
}
'@
    Add-Type -TypeDefinition $src -ErrorAction SilentlyContinue
    $r = [DevNode]::Create($HardwareId, $infPath)
    if ($r -ne 'OK') { throw $r }
    for ($i = 0; $i -lt 15 -and [System.Windows.Forms.Screen]::AllScreens.Count -le $before; $i++) { Start-Sleep -Seconds 1 }

    $d = Get-OurDevice
    if ($d) { Write-Host "Device: $($d.Status) - $($d.FriendlyName)" -ForegroundColor Green }
    $after = [System.Windows.Forms.Screen]::AllScreens.Count
    Write-Host "`nDisplays: $before -> $after" -ForegroundColor Cyan
    [System.Windows.Forms.Screen]::AllScreens | Format-Table DeviceName, Primary, Bounds -AutoSize
    if ($after -gt $before) {
      Write-Host "SUCCESS. Set it to 'Extend these displays', then run:" -ForegroundColor Green
      Write-Host "  SuperCloneServer.exe --display auto-virtual" -ForegroundColor Cyan
    } else {
      Write-Host "Driver installed but no monitor attached yet - check Device Manager for a yellow bang." -ForegroundColor Yellow
    }
  }

  'Reset' {
    Assert-Elevated
    # Remove EVERY devnode bound to our INF, whatever it is called, then leave
    # the caller to run -Action Install once for a single clean display.
    $infs = Get-OurPublishedInf
    if (-not $infs -or $infs.Count -eq 0) { throw "Our driver package is not in the driver store." }
    Write-Host "Our package is staged as: $($infs -join ', ')"
    $ids = @(Get-OurDevice | Select-Object -ExpandProperty InstanceId)
    Write-Host "Found $($ids.Count) SuperClone devnode(s)"
    foreach ($id in $ids) { Write-Host "  removing $id"; pnputil /remove-device $id | Out-Null }
    Start-Sleep -Seconds 4
    Add-Type -AssemblyName System.Windows.Forms
    Write-Host "Displays now: $([System.Windows.Forms.Screen]::AllScreens.Count)" -ForegroundColor Cyan
    [System.Windows.Forms.Screen]::AllScreens | Format-Table DeviceName, Bounds -AutoSize
    Write-Host "Now run:  .\InstallDriver.ps1 -Action Install" -ForegroundColor Cyan
    Write-Host "`nPress Enter to close..." -ForegroundColor DarkGray; [void](Read-Host)
  }

  'Uninstall' {
    Assert-Elevated
    Get-OurDevice | ForEach-Object { pnputil /remove-device $_.InstanceId }
    Write-Host "Removed. (Test-signing left ON; disable with: bcdedit /set testsigning off + reboot)" -ForegroundColor Green
  }
}
