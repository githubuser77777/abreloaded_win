# Converts a PNG into a multi-resolution Windows .ico (PNG-compressed entries).
# Used by CMakeLists.txt to turn the game's own launcher icon (from the user's APK or
# extracted APK folder) into the executable's icon at build time; the icon is never committed.
param(
    [string]$Png = "",
    [string]$Apk = "",   # read res/mipmap-xxxhdpi-v4/app_icon.png from this APK instead of -Png
    [Parameter(Mandatory = $true)][string]$Out
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

if ($Apk) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [System.IO.Compression.ZipFile]::OpenRead($Apk)
    try {
        $entry = $zip.GetEntry("res/mipmap-xxxhdpi-v4/app_icon.png")
        if (-not $entry) { throw "res/mipmap-xxxhdpi-v4/app_icon.png not found in $Apk" }
        $buf = New-Object System.IO.MemoryStream
        $es = $entry.Open(); $es.CopyTo($buf); $es.Dispose()
    } finally { $zip.Dispose() }
    $buf.Position = 0
    $src = [System.Drawing.Image]::FromStream($buf)
} else {
    $src = [System.Drawing.Image]::FromFile($Png)
}
$sizes = 16, 20, 24, 32, 40, 48, 64, 96, 128, 256
$entries = @()
foreach ($s in $sizes) {
    $bmp = New-Object System.Drawing.Bitmap($s, $s, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)
    $g.DrawImage($src, 0, 0, $s, $s)
    $g.Dispose()
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    $entries += , @{ Size = $s; Data = $ms.ToArray() }
}
$src.Dispose()

$ms = New-Object System.IO.MemoryStream
$w = New-Object System.IO.BinaryWriter($ms)
$w.Write([UInt16]0); $w.Write([UInt16]1); $w.Write([UInt16]$entries.Count)   # ICONDIR
$offset = 6 + 16 * $entries.Count
foreach ($e in $entries) {                                                     # ICONDIRENTRY
    $dim = if ($e.Size -ge 256) { 0 } else { $e.Size }
    $w.Write([Byte]$dim); $w.Write([Byte]$dim); $w.Write([Byte]0); $w.Write([Byte]0)
    $w.Write([UInt16]1); $w.Write([UInt16]32)
    $w.Write([UInt32]$e.Data.Length); $w.Write([UInt32]$offset)
    $offset += $e.Data.Length
}
foreach ($e in $entries) { $w.Write($e.Data) }
$w.Flush()
New-Item -ItemType Directory -Force (Split-Path -Parent $Out) | Out-Null
[System.IO.File]::WriteAllBytes($Out, $ms.ToArray())
