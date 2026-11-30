Add-Type -AssemblyName System.Drawing

$outDirs = @(
    "D:\Projects\desklens\apps\desktop\src-tauri\icons",
    "D:\Projects\desklens\apps\android\src-tauri\icons"
)
foreach ($d in $outDirs) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}

function New-DeskLensBitmap([int]$size) {
    $bmp = New-Object System.Drawing.Bitmap($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.Clear([System.Drawing.Color]::Transparent)

    $pad = [float]($size * 0.06)
    $rectSize = [float]($size - $pad * 2)
    $radius = [float]($size * 0.22)
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = $radius * 2
    $path.AddArc($pad, $pad, $d, $d, 180, 90)
    $path.AddArc($pad + $rectSize - $d, $pad, $d, $d, 270, 90)
    $path.AddArc($pad + $rectSize - $d, $pad + $rectSize - $d, $d, $d, 0, 90)
    $path.AddArc($pad, $pad + $rectSize - $d, $d, $d, 90, 90)
    $path.CloseFigure()

    $bgBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
        (New-Object System.Drawing.PointF(0, 0)),
        (New-Object System.Drawing.PointF($size, $size)),
        ([System.Drawing.Color]::FromArgb(255, 17, 24, 39)),
        ([System.Drawing.Color]::FromArgb(255, 11, 15, 23))
    )
    $g.FillPath($bgBrush, $path)

    $borderPen = New-Object System.Drawing.Pen(([System.Drawing.Color]::FromArgb(255, 59, 130, 246)), [Math]::Max(1.0, $size * 0.03))
    $g.DrawPath($borderPen, $path)

    # Outer lens ring
    $ringR = $size * 0.28
    $cx = $size * 0.5
    $cy = $size * 0.5
    $ringPen = New-Object System.Drawing.Pen(([System.Drawing.Color]::FromArgb(255, 56, 189, 248)), [Math]::Max(2.0, $size * 0.065))
    $g.DrawEllipse($ringPen, [float]($cx - $ringR), [float]($cy - $ringR), [float]($ringR * 2), [float]($ringR * 2))

    # Inner iris
    $irisR = $size * 0.14
    $irisBrush = New-Object System.Drawing.SolidBrush(([System.Drawing.Color]::FromArgb(255, 59, 130, 246)))
    $g.FillEllipse($irisBrush, [float]($cx - $irisR), [float]($cy - $irisR), [float]($irisR * 2), [float]($irisR * 2))

    # Specular glint
    $glintR = $size * 0.045
    $glintBrush = New-Object System.Drawing.SolidBrush(([System.Drawing.Color]::FromArgb(240, 255, 255, 255)))
    $g.FillEllipse($glintBrush, [float]($cx - $irisR * 0.55), [float]($cy - $irisR * 0.55), [float]($glintR * 2), [float]($glintR * 2))

    $glintBrush.Dispose()
    $irisBrush.Dispose()
    $ringPen.Dispose()
    $borderPen.Dispose()
    $bgBrush.Dispose()
    $path.Dispose()
    $g.Dispose()
    return $bmp
}

function Save-Ico([string]$icoPath) {
    $sizes = @(16, 32, 48, 256)
    $pngs = @()
    foreach ($s in $sizes) {
        $bmp = New-DeskLensBitmap $s
        $ms = New-Object System.IO.MemoryStream
        $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
        $pngs += ,@($s, $ms.ToArray())
        $ms.Dispose()
    }
    $fs = [System.IO.File]::Open($icoPath, [System.IO.FileMode]::Create)
    $bw = New-Object System.IO.BinaryWriter($fs)
    $bw.Write([uint16]0) # reserved
    $bw.Write([uint16]1) # icon type
    $bw.Write([uint16]$pngs.Count)
    $offset = 6 + (16 * $pngs.Count)
    foreach ($item in $pngs) {
        $s = $item[0]
        $bytes = $item[1]
        $wByte = if ($s -ge 256) { [byte]0 } else { [byte]$s }
        $bw.Write($wByte)
        $bw.Write($wByte)
        $bw.Write([byte]0)
        $bw.Write([byte]0)
        $bw.Write([uint16]1)
        $bw.Write([uint16]32)
        $bw.Write([uint32]$bytes.Length)
        $bw.Write([uint32]$offset)
        $offset += $bytes.Length
    }
    foreach ($item in $pngs) {
        $bw.Write($item[1])
    }
    $bw.Flush()
    $bw.Dispose()
    $fs.Dispose()
}

foreach ($dir in $outDirs) {
    $specs = @{
        "icon.png"      = 512
        "128x128@2x.png"= 256
        "128x128.png"   = 128
        "32x32.png"     = 32
    }
    foreach ($kv in $specs.GetEnumerator()) {
        $bmp = New-DeskLensBitmap $kv.Value
        $bmp.Save((Join-Path $dir $kv.Key), [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
    }
    Save-Ico (Join-Path $dir "icon.ico")
}
Write-Output "Generated DeskLens icons in all target directories."
