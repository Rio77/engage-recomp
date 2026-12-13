param(
    [Parameter(Mandatory)] [string] $Png,
    [Parameter(Mandatory)] [string] $Icon
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$parentDir = [IO.Path]::GetDirectoryName($Icon)
if ($parentDir) { [void][IO.Directory]::CreateDirectory($parentDir) }
$source = [Drawing.Image]::FromFile((Resolve-Path -LiteralPath $Png).Path)

function New-ResizedBitmap([Drawing.Image] $src, [int] $size) {
    $bmp = [Drawing.Bitmap]::new($size, $size, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [Drawing.Graphics]::FromImage($bmp)
    try {
        $g.Clear([Drawing.Color]::Transparent)
        $g.InterpolationMode = [Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $g.PixelOffsetMode = [Drawing.Drawing2D.PixelOffsetMode]::HighQuality
        $g.SmoothingMode = [Drawing.Drawing2D.SmoothingMode]::HighQuality
        $scale = $size / [Math]::Max($src.Width, $src.Height)
        $width = [Math]::Max(1, [int][Math]::Round($src.Width * $scale))
        $height = [Math]::Max(1, [int][Math]::Round($src.Height * $scale))
        $g.DrawImage($src, [int](($size - $width) / 2), [int](($size - $height) / 2), $width, $height)
    } finally { $g.Dispose() }
    return $bmp
}

function Convert-BitmapToDib([Drawing.Bitmap] $bmp) {
    $w = $bmp.Width
    $h = $bmp.Height
    $rect = [Drawing.Rectangle]::new(0, 0, $w, $h)
    $bits = $bmp.LockBits($rect, [Drawing.Imaging.ImageLockMode]::ReadOnly, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
    try {
        $stride = [Math]::Abs($bits.Stride)
        $raw = New-Object byte[] ($stride * $h)
        [Runtime.InteropServices.Marshal]::Copy($bits.Scan0, $raw, 0, $raw.Length)
    } finally { $bmp.UnlockBits($bits) }

    $andStride = [int]([Math]::Floor(($w + 31) / 32) * 4)
    $xorSize = $w * $h * 4
    $andSize = $andStride * $h
    $ms = [IO.MemoryStream]::new()
    $bw = [IO.BinaryWriter]::new($ms)
    try {
        $bw.Write([uint32]40)                 # biSize
        $bw.Write([int32]$w)                  # biWidth
        $bw.Write([int32]($h * 2))            # biHeight (XOR + AND)
        $bw.Write([uint16]1)                  # biPlanes
        $bw.Write([uint16]32)                 # biBitCount
        $bw.Write([uint32]0)                  # biCompression (BI_RGB)
        $bw.Write([uint32]($xorSize + $andSize))
        $bw.Write([int32]0)
        $bw.Write([int32]0)
        $bw.Write([uint32]0)
        $bw.Write([uint32]0)

        for ($y = $h - 1; $y -ge 0; $y--) {
            $bw.Write($raw, $y * $stride, $w * 4)
        }
        $andRow = New-Object byte[] $andStride
        for ($y = $h - 1; $y -ge 0; $y--) {
            [Array]::Clear($andRow, 0, $andRow.Length)
            $rowOff = $y * $stride
            for ($x = 0; $x -lt $w; $x++) {
                if ($raw[$rowOff + $x * 4 + 3] -eq 0) {
                    $andRow[[int][Math]::Floor($x / 8)] = $andRow[[int][Math]::Floor($x / 8)] -bor (1 -shl (7 - ($x % 8)))
                }
            }
            $bw.Write($andRow, 0, $andRow.Length)
        }
        $bw.Flush()
        return ,$ms.ToArray()
    } finally {
        $bw.Dispose()
        $ms.Dispose()
    }
}

try {
    $entries = @()
    foreach ($sz in @(16, 32, 48)) {
        $bmp = New-ResizedBitmap $source $sz
        try {
            $entries += @{ Size = $sz; Data = (Convert-BitmapToDib $bmp) }
        } finally { $bmp.Dispose() }
    }
    $bmp256 = New-ResizedBitmap $source 256
    $png256 = [IO.MemoryStream]::new()
    try {
        $bmp256.Save($png256, [Drawing.Imaging.ImageFormat]::Png)
        $entries += @{ Size = 256; Data = $png256.ToArray() }
    } finally {
        $png256.Dispose()
        $bmp256.Dispose()
    }

    $writer = [IO.BinaryWriter]::new([IO.File]::Create($Icon))
    try {
        $writer.Write([uint16]0)
        $writer.Write([uint16]1)
        $writer.Write([uint16]$entries.Count)
        $offset = 6 + 16 * $entries.Count
        foreach ($entry in $entries) {
            [byte[]]$data = $entry.Data
            $dim = if ($entry.Size -ge 256) { [byte]0 } else { [byte]$entry.Size }
            $writer.Write([byte]$dim)
            $writer.Write([byte]$dim)
            $writer.Write([byte]0)
            $writer.Write([byte]0)
            $writer.Write([uint16]1)
            $writer.Write([uint16]32)
            $writer.Write([uint32]$data.Length)
            $writer.Write([uint32]$offset)
            $offset += $data.Length
        }
        foreach ($entry in $entries) {
            [byte[]]$data = $entry.Data
            $writer.Write($data, 0, $data.Length)
        }
    } finally { $writer.Dispose() }
} finally {
    $source.Dispose()
}
