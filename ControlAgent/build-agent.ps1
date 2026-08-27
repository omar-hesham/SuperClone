# Build the SuperClone shell-uid input-injection agent (ControlAgent) into a DEX.
#
# Run from the repo root:
#   powershell -ExecutionPolicy Bypass -File ControlAgent/build-agent.ps1
#
# Requires:
#   - %LOCALAPPDATA%\Android\Sdk\platforms\android-*\android.jar
#   - %LOCALAPPDATA%\Android\Sdk\build-tools\<ver>\d8[.bat]
# Both ship with a normal Android SDK install.

$ErrorActionPreference = "Stop"

$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
$SdkRoot = Join-Path $env:LOCALAPPDATA "Android\Sdk"

# --- Locate the newest android.jar platform -------------------------------
$platformsDir = Join-Path $SdkRoot "platforms"
$androidJar = $null
$highest = -1
if (Test-Path $platformsDir) {
    Get-ChildItem $platformsDir -Directory | ForEach-Object {
        if ($_.Name -match '^android-(\d+)$') {
            $v = [int]$Matches[1]
            $cand = Join-Path $_.FullName "android.jar"
            if (($v -gt $highest) -and (Test-Path $cand)) {
                $highest = $v
                $androidJar = $cand
            }
        }
    }
}
if (-not $androidJar) {
    Write-Error "android.jar not found under $platformsDir"
    exit 1
}
Write-Host "Using android.jar: $androidJar"

# --- Locate the newest d8 in build-tools ----------------------------------
$buildToolsDir = Join-Path $SdkRoot "build-tools"
$d8 = $null
if (Test-Path $buildToolsDir) {
    Get-ChildItem $buildToolsDir -Directory | Sort-Object Name -Descending | ForEach-Object {
        if (-not $d8) {
            $candBat = Join-Path $_.FullName "d8.bat"
            $candExe = Join-Path $_.FullName "d8.exe"
            $candBin = Join-Path $_.FullName "d8"
            if (Test-Path $candBat) { $script:d8 = $candBat }
            elseif (Test-Path $candExe) { $script:d8 = $candExe }
            elseif (Test-Path $candBin) { $script:d8 = $candBin }
        }
    }
}
if (-not $d8) {
    Write-Error "d8 not found under $buildToolsDir"
    exit 1
}
Write-Host "Using d8: $d8"

# --- Compile --------------------------------------------------------------
$srcDir   = Join-Path $PSScriptRoot "src"
$classesDir = Join-Path $PSScriptRoot "build\classes"
$buildDir   = Join-Path $PSScriptRoot "build"

if (Test-Path $buildDir) { Remove-Item $buildDir -Recurse -Force }
New-Item -ItemType Directory -Path $classesDir -Force | Out-Null

$srcFiles = @(
    (Join-Path $srcDir "com\superclone\control\InjectorCore.java"),
    (Join-Path $srcDir "com\superclone\control\Injector.java"),
    (Join-Path $srcDir "com\superclone\control\Server.java")
)
& javac -source 1.8 -target 1.8 -bootclasspath "$androidJar" -d "$classesDir" $srcFiles
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# --- Dexify ---------------------------------------------------------------
# d8 does not glob - expand the wildcard to an explicit file list, or it treats
# the literal "*.class" as a path and dies on the space in the repo path.
$classFiles = Get-ChildItem (Join-Path $classesDir "com\superclone\control\*.class") | ForEach-Object { $_.FullName }
& "$d8" --output "$buildDir" $classFiles
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$dexPath = Join-Path $buildDir "classes.dex"
if (-not (Test-Path $dexPath)) {
    Write-Error "classes.dex was not produced"
    exit 1
}

Write-Host "=================================================="
Write-Host "DEX BUILT: $dexPath"
Write-Host "  - Injector   (standalone tap test: Injector tap <x> <y>)"
Write-Host "  - Server     (K1 socket agent:       Server server <sock> <w> <h>)"
Write-Host "=================================================="
