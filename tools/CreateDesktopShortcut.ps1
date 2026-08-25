<#
  Creates/refreshes the desktop shortcut so ONE double-click:
    1. installs the latest packaged APK onto the tablet (if it is connected),
    2. starts the server,
    3. opens the client app on the tablet.

  The old shortcut pointed straight at the exe, which could never refresh the
  tablet app. This one drives the packaged launcher, which already does all
  three steps in the safe order (APK BEFORE the server saturates adb).
#>
$ErrorActionPreference = 'Stop'
$root   = Split-Path -Parent $PSScriptRoot
$pkgDir = Join-Path $root 'SuperClone'
$ps1    = Join-Path $pkgDir 'Start SuperClone.ps1'
if (-not (Test-Path $ps1)) { throw "Launcher missing: $ps1" }

$desktops = @(
    (Join-Path $env:USERPROFILE 'OneDrive\Desktop'),
    (Join-Path $env:USERPROFILE 'Desktop')
) | Where-Object { Test-Path $_ } | Select-Object -First 1

$shell = New-Object -ComObject WScript.Shell
$lnk = $shell.CreateShortcut((Join-Path $desktops 'SuperClone.lnk'))
$lnk.TargetPath       = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$lnk.Arguments        = "-ExecutionPolicy Bypass -NoProfile -File `"$ps1`" -InstallApp"
$lnk.WorkingDirectory = $pkgDir
$lnk.IconLocation     = Join-Path $pkgDir 'superclone.ico'
$lnk.WindowStyle      = 7   # minimized: a console exists for Ctrl+C, without shouting
$lnk.Description       = 'SuperClone - install latest tablet app and start'
$lnk.Save()

Write-Host "Shortcut written: $(Join-Path $desktops 'SuperClone.lnk')"
