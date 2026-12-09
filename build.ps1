# Configure and build the Windows wrapper with MSVC + Ninja.
# Usage: powershell -ExecutionPolicy Bypass -File windows\build.ps1 [-Config RelWithDebInfo|Debug|Release] [-Clean]
param(
    [string]$Config = "RelWithDebInfo",
    [switch]$Clean
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$build = Join-Path $root "build"

$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Visual Studio with the C++ x64 tools was not found" }
$vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"
# Use the Ninja that ships with Visual Studio; other ninja builds on PATH (e.g. MSYS) break MSVC flags.
$ninja = Join-Path $vs "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
if (-not (Test-Path $ninja)) { $ninja = "ninja" }

if ($Clean -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }

$cmd = "call `"$vcvars`" >nul && cmake -S `"$root`" -B `"$build`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$ninja`" -DCMAKE_BUILD_TYPE=$Config && cmake --build `"$build`""
& $env:ComSpec /c $cmd
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
Write-Host "Built: $build\abreloaded_win.exe"
