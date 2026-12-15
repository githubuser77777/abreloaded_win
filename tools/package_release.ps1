# Packages a -Release build for GitHub releases: build\dist\abreloaded_win-<version>-windows-x64.exe
# (single self-contained file; SDL2 and every other library are linked in, and their license
# texts are embedded, see --licenses) plus its .sha256. Called by build.ps1 -Release.
param([Parameter(Mandatory = $true)][string]$BuildDir)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)

$version = (Select-String -Path (Join-Path $root "CMakeLists.txt") -Pattern 'project\(abreloaded_win VERSION ([\d.]+)').Matches[0].Groups[1].Value
$name = "abreloaded_win-$version-windows-x64.exe"
$dist = Join-Path $root "build\dist"
New-Item -ItemType Directory -Force $dist | Out-Null

$src = Join-Path $BuildDir "abreloaded_win.exe"
$lic = & $src --licenses | Out-String
if ($lic -notmatch 'SDL2' -or $lic -notmatch 'dynarmic') { throw "license texts are not embedded in $src" }

$exe = Join-Path $dist $name
Copy-Item $src $exe -Force
$hash = (Get-FileHash $exe -Algorithm SHA256).Hash.ToLower()
Set-Content -Path "$exe.sha256" -Value "$hash  $name" -Encoding ascii
Write-Host "Packaged: $exe"
Write-Host "SHA-256:  $hash"
