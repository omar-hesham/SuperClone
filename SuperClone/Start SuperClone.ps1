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
try {
    Wait-Process -Id $server.Id
} finally {
    if (-not $server.HasExited) { Stop-Process -Id $server.Id -Force }
    Write-Host 'Stopped.' -ForegroundColor Cyan
}
