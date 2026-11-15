<#
.SYNOPSIS
    Configure, build (Release, x64), verify and package the 16ch IR Renderer for Windows.

.DESCRIPTION
    1. Configures windows/CMakeLists.txt with the Visual Studio 2022 generator (x64).
    2. Builds the Release configuration (static CRT /MT -> no VC++ redistributable needed).
    3. Runs ir-renderer-tests.exe; aborts packaging if any verification test fails.
    4. Assembles a portable folder under dist/16ch-IR-Renderer-Windows/ and a zip next to it.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1
    powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1 -SkipTests
#>
[CmdletBinding()]
param(
    [string]$CMake = "",
    [string]$Config = "Release",
    [string]$PkgName = "16ch-IR-Renderer-Windows",
    [switch]$SkipTests,
    [switch]$NoZip
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$RepoDir   = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$SourceDir = Join-Path $RepoDir "windows"
$BuildDir  = Join-Path $RepoDir "build\windows"
$DistRoot  = Join-Path $RepoDir "dist"
$PkgDir    = Join-Path $DistRoot $PkgName
$AppExeName = "16ch IR Renderer.exe"

function Write-Step([string]$Message) {
    Write-Host ""
    Write-Host "==> $Message" -ForegroundColor Cyan
}

function Resolve-CMake {
    if ($CMake -and (Test-Path $CMake)) { return $CMake }
    $default = "C:\Program Files\CMake\bin\cmake.exe"
    if (Test-Path $default) { return $default }
    $cmd = Get-Command cmake -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw "cmake.exe not found. Install CMake or pass -CMake <path>."
}

$CMakeExe = Resolve-CMake

# ---------------------------------------------------------------------------
Write-Step "Configuring ($CMakeExe)"
& $CMakeExe -S $SourceDir -B $BuildDir -G "Visual Studio 17 2022" -A x64
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed (exit $LASTEXITCODE)." }

Write-Step "Building $Config"
& $CMakeExe --build $BuildDir --config $Config --parallel
if ($LASTEXITCODE -ne 0) { throw "CMake build failed (exit $LASTEXITCODE)." }

$OutDir  = Join-Path $BuildDir $Config
$AppExe  = Join-Path $OutDir "ir-renderer-16ch.exe"
$AsioDll = Join-Path $OutDir "ir16_virtual_asio.dll"
$TestExe = Join-Path $OutDir "ir-renderer-tests.exe"
$QuestExe = Join-Path $OutDir "quest-osc-bridge.exe"
foreach ($f in @($AppExe, $AsioDll, $QuestExe, $TestExe)) {
    if (-not (Test-Path $f)) { throw "Expected build output missing: $f" }
}

# ---------------------------------------------------------------------------
if (-not $SkipTests) {
    Write-Step "Running verification tests"
    Push-Location $OutDir
    try {
        & $TestExe
        $testExit = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    if ($testExit -ne 0) { throw "Verification tests FAILED (exit $testExit). Package not created." }
    Write-Host "All verification tests passed." -ForegroundColor Green
} else {
    Write-Warning "Skipping verification tests (-SkipTests)."
}

# ---------------------------------------------------------------------------
Write-Step "Assembling portable package: $PkgDir"
if (Test-Path $PkgDir) { Remove-Item -Recurse -Force $PkgDir }
New-Item -ItemType Directory -Force -Path $PkgDir | Out-Null

Copy-Item $AppExe (Join-Path $PkgDir $AppExeName)
Copy-Item $AsioDll (Join-Path $PkgDir "ir16_virtual_asio.dll")
Copy-Item $QuestExe (Join-Path $PkgDir "quest-osc-bridge.exe")

$questBat = @'
@echo off
setlocal
set "PORT=%~1"
if "%PORT%"=="" (
    set /p PORT="OSC UDP Port (Enter for 8000): "
)
if "%PORT%"=="" set "PORT=8000"
echo Starting Quest 3 / Virtual Desktop OpenXR -^> OSC bridge on 127.0.0.1:%PORT% ...
"%~dp0quest-osc-bridge.exe" --ip 127.0.0.1 --port %PORT%
pause
'@
Set-Content -Encoding ASCII -Path (Join-Path $PkgDir "start-quest-osc.bat") -Value $questBat

$regBat = @'
@echo off
setlocal
set "DLL=%~dp0ir16_virtual_asio.dll"
if not exist "%DLL%" (
    echo Missing "%DLL%"
    pause
    exit /b 1
)
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath 'regsvr32.exe' -ArgumentList '\"%DLL%\"' -Verb RunAs"
    exit /b %errorlevel%
)
regsvr32 "%DLL%"
'@
Set-Content -Encoding ASCII -Path (Join-Path $PkgDir "register-virtual-asio.bat") -Value $regBat

$unregBat = @'
@echo off
setlocal
set "DLL=%~dp0ir16_virtual_asio.dll"
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -Command "Start-Process -FilePath 'regsvr32.exe' -ArgumentList '/u','\"%DLL%\"' -Verb RunAs"
    exit /b %errorlevel%
)
regsvr32 /u "%DLL%"
'@
Set-Content -Encoding ASCII -Path (Join-Path $PkgDir "unregister-virtual-asio.bat") -Value $unregBat

$BuiltInSrc = Join-Path $RepoDir "Sources\Resources\BuiltInIR"
$BuiltInDst = Join-Path $PkgDir "Resources\BuiltInIR"
foreach ($preset in @("AppleMusic", "DolbyRenderer")) {
    $dst = Join-Path $BuiltInDst $preset
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    $srcReadme = Join-Path (Join-Path $BuiltInSrc $preset) "README.txt"
    if (Test-Path $srcReadme) {
        Copy-Item $srcReadme (Join-Path $dst "README.txt")
    } else {
        Set-Content -Encoding UTF8 -Path (Join-Path $dst "README.txt") -Value @"
Place ir_ch01.wav ... ir_ch16.wav (stereo: ch1 = left ear, ch2 = right ear, identical sample rate) here
to enable the $preset reference IR source. The repository does not ship reference IR material.
"@
    }
}

$readme = @"
16ch IR Renderer - Windows portable build
=========================================

Start
-----
Double-click "16ch IR Renderer.exe". No installation and no Visual C++ runtime are required
(the program is statically linked against the MSVC runtime). Built for Windows 10/11 x64.

Folder layout
-------------
  16ch IR Renderer.exe
  ir16_virtual_asio.dll              <- optional user-mode 16ch ASIO bridge (for Dolby Atmos Renderer / DAWs)
  quest-osc-bridge.exe               <- Quest 3 / Virtual Desktop (VDXR) OpenXR -> OSC UDP head-tracking bridge
  start-quest-osc.bat                <- double-click launcher for quest-osc-bridge.exe (default port 8000)
  register-virtual-asio.bat          <- double-click (Admin/UAC) to register Virtual ASIO in HKLM\SOFTWARE\ASIO
  unregister-virtual-asio.bat        <- double-click (Admin/UAC) to unregister Virtual ASIO
  Resources\BuiltInIR\AppleMusic\      <- optional reference IRs: ir_ch01.wav ... ir_ch16.wav
  Resources\BuiltInIR\DolbyRenderer\   <- optional reference IRs: ir_ch01.wav ... ir_ch16.wav
  README-Windows.txt

Virtual ASIO Bridge (for Dolby Atmos Renderer / DAWs, no kernel driver needed)
------------------------------------------------------------------------------
1. Run "register-virtual-asio.bat" once (accept UAC prompt). No test-signing or Secure Boot change needed.
2. In Dolby Atmos Renderer (or REAPER/Nuendo/Cubase), select ASIO driver "IR16 Virtual ASIO (16ch)"
   and configure Room Setup to 9.1.6 (Outputs 1..16).
3. In 16ch IR Renderer, choose "IR16 Virtual ASIO (16ch Bridge)" as the realtime input device and your
   headphones/DAC as output device, match sample rate (e.g. 48000 Hz or 96000 Hz), and start rendering.

Reference IR folders ship empty (README only). Selecting a reference source that is not installed
shows a clear message and the renderer keeps using the source that was already playing.

Data locations
--------------
  Session library (default) : %USERPROFILE%\Music\16ch IR Renderer\Sessions  (changeable in the UI)
  Settings                  : %APPDATA%\16ch IR Renderer\settings.json
Sessions measured with the macOS version (manifest.json + ir\ir_ch01.wav ... ir_ch16.wav) can be
copied into the session library unchanged.

Realtime rendering
------------------
1. Choose a 16-channel input device (for example a multichannel virtual audio cable) and an output
   device. Rendering uses the first two output channels (L/R).
2. Input, IR and output sample rates must match (shared-mode WASAPI mix format). Mismatch is reported.
3. Default block 512, Trim 0 dB. Prefill / Trim / other advanced parameters are in Global Settings.
4. IR source buttons (current session / Apple Music reference / Dolby Renderer reference) switch the
   running engine immediately with a short crossfade; no restart is required.

Head tracking
-------------
Default UDP port 8000 (configurable in UI 1..65535), OSC messages such as "/ypr ,fff" (yaw, pitch, roll in
degrees, big-endian), and single-axis messages (address containing "yaw" / "roll", otherwise pitch). Allow the
chosen UDP port through Windows Firewall if the tracker/Quest 3 is on the LAN.

For Quest 3 + Virtual Desktop (VDXR / OpenXR on Windows):
1. Keep Virtual Desktop OpenXR runtime active (VD Streamer -> Options -> OpenXR Runtime = VDXR).
2. Double-click "start-quest-osc.bat" (or run "quest-osc-bridge.exe --port 8000").
3. Press Z or Space inside the console window to re-zero your forward heading.

Measurement
-----------
Open "IR测试" next to "刷新IR列表". Default stimulus -18 dBFS, 16 serial log sweeps, stereo recording.
All channels share one crop start and one gain (global peak <= 0.25). Clipped recordings (|x| >= 0.999)
are flagged.

Offline rendering
-----------------
Multichannel WAV in, stereo Float32 WAV out with full convolution tail and 0.98 global peak normalization
(absolute level therefore differs from realtime, which uses Trim + hard clip to [-1, 1]).

Build from source
-----------------
  powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1
Requires Visual Studio 2022 (Desktop C++ workload) and CMake >= 3.20.
"@
Set-Content -Encoding UTF8 -Path (Join-Path $PkgDir "README-Windows.txt") -Value $readme

# ---------------------------------------------------------------------------
Write-Step "Verifying package"
$required = @(
    $AppExeName,
    "ir16_virtual_asio.dll",
    "quest-osc-bridge.exe",
    "start-quest-osc.bat",
    "register-virtual-asio.bat",
    "unregister-virtual-asio.bat",
    "README-Windows.txt",
    "Resources\BuiltInIR\AppleMusic\README.txt",
    "Resources\BuiltInIR\DolbyRenderer\README.txt"
)
foreach ($rel in $required) {
    $p = Join-Path $PkgDir $rel
    if (-not (Test-Path $p)) { throw "Package verification failed, missing: $rel" }
    Write-Host ("  OK  {0}" -f $rel)
}

# Neither the exe nor the ASIO DLL may depend on dynamic VC++ runtime DLLs.
$dumpbin = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\2022\*\VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1
if ($dumpbin) {
    foreach ($binName in @($AppExeName, "ir16_virtual_asio.dll", "quest-osc-bridge.exe")) {
        $deps = & $dumpbin.FullName /nologo /dependents (Join-Path $PkgDir $binName) |
            Where-Object { $_ -match '^\s+\S+\.dll\s*$' } | ForEach-Object { $_.Trim() }
        Write-Host "  $binName DLL imports: $($deps -join ', ')"
        $bad = $deps | Where-Object { $_ -match '^(msvcp|vcruntime|concrt|ucrtbased|msvcr)' }
        if ($bad) { throw "$binName depends on VC++ runtime DLLs: $($bad -join ', ')" }
    }
    Write-Host "  OK  no VC++ redistributable dependency"
} else {
    Write-Warning "dumpbin.exe not found; skipped DLL dependency check."
}

if (-not $NoZip) {
    $zip = Join-Path $DistRoot "$PkgName.zip"
    if (Test-Path $zip) { Remove-Item -Force $zip }
    Compress-Archive -Path $PkgDir -DestinationPath $zip
    Write-Host "  Zip: $zip"
}

Write-Host ""
Write-Host "Package ready: $PkgDir" -ForegroundColor Green
