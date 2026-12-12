param(
    [Parameter(Mandatory)] [string] $Png,
    [Parameter(Mandatory)] [string] $Icon
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
[void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Icon))
$source = [Drawing.Image]::FromFile((Resolve-Path -LiteralPath $Png).Path)
$bitmap = [Drawing.Bitmap]::new(256, 256)
$pngData = [IO.MemoryStream]::new()
try {
    $graphics = [Drawing.Graphics]::FromImage($bitmap)
    try {
        $graphics.InterpolationMode = [Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $scale = 256 / [Math]::Max($source.Width, $source.Height)
        $width = [int]($source.Width * $scale)
        $height = [int]($source.Height * $scale)
        $graphics.DrawImage($source, [int]((256 - $width) / 2), [int]((256 - $height) / 2), $width, $height)
    } finally { $graphics.Dispose() }
    $bitmap.Save($pngData, [Drawing.Imaging.ImageFormat]::Png)
    $writer = [IO.BinaryWriter]::new([IO.File]::Create($Icon))
    try {
        $writer.Write([uint16]0)   # reserved
        $writer.Write([uint16]1)   # icon
        $writer.Write([uint16]1)   # one image
        $writer.Write([uint32]0)   # 256 x 256, no palette, reserved byte
        $writer.Write([uint16]1)   # color planes
        $writer.Write([uint16]32)  # bits per pixel
        $writer.Write([uint32]$pngData.Length)
        $writer.Write([uint32]22)
        $writer.Write($pngData.ToArray())
    } finally { $writer.Dispose() }
} finally {
    $pngData.Dispose()
    $bitmap.Dispose()
    $source.Dispose()
}
