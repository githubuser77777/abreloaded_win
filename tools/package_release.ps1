# Packages a -Release build into build\dist\abreloaded_win-<version>-windows-x64.zip:
# the exe (SDL2 is linked in), the project's LICENSE/README/THIRD_PARTY_NOTICES and the license
# texts of every library compiled into the binary. Called by build.ps1 -Release.
param([Parameter(Mandatory = $true)][string]$BuildDir)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$deps = Join-Path $BuildDir "_deps"

$version = (Select-String -Path (Join-Path $root "CMakeLists.txt") -Pattern 'project\(abreloaded_win VERSION ([\d.]+)').Matches[0].Groups[1].Value
$name = "abreloaded_win-$version-windows-x64"
$stage = Join-Path $root "build\dist\$name"
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force (Join-Path $stage "licenses") | Out-Null

Copy-Item (Join-Path $BuildDir "abreloaded_win.exe") $stage
Copy-Item (Join-Path $root "LICENSE") (Join-Path $stage "LICENSE.txt")
Copy-Item (Join-Path $root "README.md") (Join-Path $stage "README.md")
Copy-Item (Join-Path $root "THIRD_PARTY_NOTICES.md") (Join-Path $stage "THIRD_PARTY_NOTICES.md")

# Third-party license texts: <name in zip> = <path under _deps>
$licenses = [ordered]@{
    "dynarmic.txt"      = "dynarmic-src\LICENSE.txt"
    "fmt.txt"           = "dynarmic-src\externals\fmt\LICENSE"
    "mcl.txt"           = "dynarmic-src\externals\mcl\LICENSE"
    "robin-map.txt"     = "dynarmic-src\externals\robin-map\LICENSE"
    "xbyak.txt"         = "dynarmic-src\externals\xbyak\COPYRIGHT"
    "zydis.txt"         = "dynarmic-src\externals\zydis\LICENSE"
    "zycore.txt"        = "dynarmic-src\externals\zycore\LICENSE"
    "SDL2.txt"          = "sdl2-src\LICENSE.txt"
    "zlib.txt"          = "zlib-src\LICENSE"
    "astc-encoder.txt"  = "astcenc-src\LICENSE.txt"
    "lz4.txt"           = "lz4-src\lib\LICENSE"
    "boost.txt"         = "boost_headers-src\LICENSE_1_0.txt"
    "Vulkan-Headers.md" = "vulkan_headers-src\LICENSE.md"
}
$missing = @()
foreach ($k in $licenses.Keys) {
    $src = Join-Path $deps $licenses[$k]
    if (-not (Test-Path $src)) {
        # dynarmic's externals may sit one level deeper depending on the submodule layout
        $alt = Get-ChildItem (Split-Path -Parent $src) -File -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match '^(LICEN[SC]E|COPYING|COPYRIGHT)' } | Select-Object -First 1
        if ($alt) { $src = $alt.FullName } else { $missing += $licenses[$k]; continue }
    }
    Copy-Item $src (Join-Path $stage "licenses\$k")
}
if ($missing) { throw "license files not found: $($missing -join ', ')" }

$zip = Join-Path $root "build\dist\$name.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
Set-Content -Path "$zip.sha256" -Value "$hash  $name.zip" -Encoding ascii
Copy-Item (Join-Path $BuildDir "abreloaded_win.exe") (Join-Path $root "build\dist\abreloaded_win-$version-windows-x64.exe")
Write-Host "Packaged: $zip"
Write-Host "SHA-256:  $hash"
