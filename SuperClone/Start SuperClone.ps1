<#
  SuperClone - turn the MatePad into a pen display for the PC.

  Plug the tablet in with a DATA cable, then run this. It starts the PC server,
  opens the app on the tablet, and shuts down cleanly on Ctrl+C.

  Options:
    -Quality sharp|balanced|smooth   picture vs smoothness   (default sharp)
    -Display  auto-virtual|N         which screen to send    (default auto-virtual)
    -Bitrate  42                     Mbit/s. Higher is FASTER, not just prettier -
                                     a low bitrate makes the encoder choke on fast
                                     brush strokes. Measured: 12 Mbit = 197ms per
                                     frame, 45 Mbit = 3.6ms.
    -InstallApp                      reinstall the tablet app from the APK here
#>
param(
    [string]$Quality = 'sharp',
    [string]$Display = 'auto-virtual',
    [int]$Bitrate = 0,
    [switch]$InstallApp
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$exe  = Join-Path $here 'SuperCloneServer.exe'
$apk  = Join-Path $here 'SuperClone-Client.apk'
$adb  = Join-Path $env:LOCALAPPDATA 'Android\Sdk\platform-tools\adb.exe'

if (-not (Test-Path $exe)) { throw "Missing SuperCloneServer.exe next to this script." }
if (-not (Test-Path $adb)) { throw "adb not found at $adb" }

Write-Host 'Waiting for the tablet over USB...' -ForegroundColor Cyan
$devices = $null
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline) {
    $devices = & $adb devices 2>$null | Select-String -Pattern '\sdevice$'
    if ($devices) { break }
    Start-Sleep -Milliseconds 700
}
if (-not $devices) {
    Write-Host 'No tablet found. Check that it is a DATA cable and USB debugging is on.' -ForegroundColor Yellow
    Write-Host 'Starting anyway - it will connect as soon as the tablet appears.' -ForegroundColor Yellow
}

# Installing must happen BEFORE the server starts: adb install never completes
# while video is saturating the same adb tunnel, and silently leaves the old
# app running.
if ($InstallApp) {
    if (-not (Test-Path $apk)) { throw "Missing SuperClone-Client.apk next to this script." }
    Write-Host 'Installing the tablet app...' -ForegroundColor Cyan
    & $adb install -r $apk
}

if ($Bitrate -gt 0) { $env:SUPERCLONE_BITRATE = "$Bitrate" }

Write-Host "Starting the server (display=$Display quality=$Quality)..." -ForegroundColor Cyan
$server = Start-Process -FilePath $exe `
    -ArgumentList "--display $Display --quality $Quality" `
    -PassThru -NoNewWindow

Start-Sleep -Seconds 6
Write-Host 'Opening the app on the tablet...' -ForegroundColor Cyan
& $adb shell am start -n com.superclone.client/.MainActivity | Out-Null

Write-Host ''
Write-Host 'Running. Press Ctrl+C to stop.' -ForegroundColor Green

# Graceful shutdown, not a force kill. Stop-Process -Force never runs the
# server's DestroySyntheticPointerDevice, and a leaked synthetic pen wedges
# injection system-wide until reboot - which Ctrl+C here used to cause,
# because the finally block fired while the server was still exiting cleanly.
Add-Type -Namespace Win32 -Name Shutdown -MemberDefinition @'
[DllImport("user32.dll", CharSet=CharSet.Unicode)]
public static extern IntPtr FindWindow(string cls, string title);
[DllImport("user32.dll")]
public static extern bool PostMessage(IntPtr hwnd, uint msg, IntPtr w, IntPtr l);
'@ -ErrorAction SilentlyContinue
try {
    Wait-Process -Id $server.Id
} finally {
    if (-not $server.HasExited) {
        # WM_APP+2 is the server's quit message (AppUi.cpp kQuitMsg).
        # FindWindow by class works even when the window is hidden to the tray.
        # The title argument MUST be [NullString]::Value: a bare $null becomes
        # an empty string, which only matches windows titled nothing - and
        # Process.MainWindowHandle is useless here anyway, because with the
        # window hidden it reports the topmost CompositionPin instead.
        $hwnd = [Win32.Shutdown]::FindWindow('SuperCloneAppWindow', [NullString]::Value)
        if ($hwnd -ne [IntPtr]::Zero) {
            [Win32.Shutdown]::PostMessage($hwnd, 0x8002, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null
            Write-Host 'Asking the server to stop cleanly...' -ForegroundColor DarkGray
        }
        $deadline = (Get-Date).AddSeconds(10)
        while (-not $server.HasExited -and (Get-Date) -lt $deadline) {
            Start-Sleep -Milliseconds 200
            $server.Refresh()
        }
        if (-not $server.HasExited) {
            Write-Host 'Server did not exit in 10s - forcing (this should never happen).' -ForegroundColor Yellow
            Stop-Process -Id $server.Id -Force
        }
    }
    Write-Host 'Stopped.' -ForegroundColor Cyan
}
