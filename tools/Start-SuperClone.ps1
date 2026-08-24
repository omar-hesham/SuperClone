<#
  Starts SuperClone: the PC server, then the tablet app.

  Just run it. It finds adb, waits for the tablet, starts the server on the
  virtual display, and launches the client. Ctrl+C stops everything.

  Optional:
    -Quality sharp|balanced|smooth   picture vs smoothness  (default sharp)
    -Display  auto-virtual|N         which screen to send   (default auto-virtual)
    -Bitrate  42                     Mbit/s. Higher is FASTER here, not just
                                     prettier - low bitrates make the encoder
                                     choke on fast brush strokes.
#>
param(
    [string]$Quality = 'sharp',
    [string]$Display = 'auto-virtual',
    [int]$Bitrate = 0
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$exe  = Join-Path $root 'WindowsServer\x64\Debug\SuperCloneServer.exe'
$apk  = Join-Path $root 'AndroidClient\app\build\outputs\apk\debug\app-debug.apk'
$adb  = Join-Path $env:LOCALAPPDATA 'Android\Sdk\platform-tools\adb.exe'

if (-not (Test-Path $exe)) { throw "Server not built. Expected: $exe" }
if (-not (Test-Path $adb)) { throw "adb not found. Expected: $adb" }

Write-Host 'Waiting for the tablet over USB...' -ForegroundColor Cyan
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline) {
    $devices = & $adb devices 2>$null | Select-String -Pattern '\sdevice$'
    if ($devices) { break }
    Start-Sleep -Milliseconds 700
}
if (-not $devices) {
    Write-Host 'No tablet. Check the cable is a DATA cable and USB debugging is on.' -ForegroundColor Yellow
    Write-Host 'It will keep retrying once the server starts.' -ForegroundColor Yellow
}

if ($Bitrate -gt 0) { $env:SUPERCLONE_BITRATE = "$Bitrate" }

Write-Host "Starting the server (display=$Display quality=$Quality)..." -ForegroundColor Cyan
$server = Start-Process -FilePath $exe `
    -ArgumentList "--display $Display --quality $Quality" `
    -PassThru -NoNewWindow

Start-Sleep -Seconds 6
Write-Host 'Launching the tablet app...' -ForegroundColor Cyan
& $adb shell am start -n com.superclone.client/.MainActivity | Out-Null

Write-Host ''
Write-Host 'Running. Press Ctrl+C here to stop.' -ForegroundColor Green
try {
    Wait-Process -Id $server.Id
} finally {
    if (-not $server.HasExited) { Stop-Process -Id $server.Id -Force }
    Write-Host 'Server stopped.' -ForegroundColor Cyan
}
