<#
  Rebuilds both halves and refreshes the ready-to-run SuperClone\ folder.
  Run this after changing server or client code so the package stays honest.
#>
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$out  = Join-Path $root 'SuperClone'
$msbuild = 'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe'

Write-Host 'Building the server (Release)...' -ForegroundColor Cyan
& $msbuild (Join-Path $root 'WindowsServer\SuperCloneServer.sln') `
    -p:Configuration=Release -p:Platform=x64 -m -v:m -nologo
if ($LASTEXITCODE -ne 0) { throw 'Server build failed.' }

Write-Host 'Building the Android client...' -ForegroundColor Cyan
Push-Location (Join-Path $root 'AndroidClient')
try {
    & .\gradlew.bat assembleDebug -q
    if ($LASTEXITCODE -ne 0) { throw 'Client build failed.' }
} finally { Pop-Location }

New-Item -ItemType Directory -Force -Path $out | Out-Null
Copy-Item (Join-Path $root 'WindowsServer\x64\Release\SuperCloneServer.exe') $out -Force
Copy-Item (Join-Path $root 'AndroidClient\app\build\outputs\apk\debug\app-debug.apk') `
          (Join-Path $out 'SuperClone-Client.apk') -Force

Write-Host "Package refreshed: $out" -ForegroundColor Green
Get-ChildItem $out | Select-Object Name, @{n='KB';e={[int]($_.Length/1KB)}} | Format-Table -AutoSize
