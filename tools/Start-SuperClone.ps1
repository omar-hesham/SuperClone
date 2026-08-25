<#
  Thin wrapper. The real launcher lives in the ready-to-run SuperClone\
  package, so startup behaviour is defined in exactly ONE place.

  This script used to launch WindowsServer\x64\Debug\SuperCloneServer.exe
  while the package ran the Release build - two launchers disagreeing about
  which binary is real is how "I changed something and nothing happened"
  mysteries are born.
#>
param(
    [string]$Quality = 'sharp',
    [string]$Display = 'auto-virtual',
    [int]$Bitrate = 0,
    [switch]$InstallApp
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$pkg  = Join-Path $root 'SuperClone\Start SuperClone.ps1'
if (-not (Test-Path $pkg)) { throw "Package launcher missing: $pkg" }

& $pkg -Quality $Quality -Display $Display -Bitrate $Bitrate -InstallApp:$InstallApp
