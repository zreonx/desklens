Add-Type -AssemblyName System.Drawing

$tauriIconDirs = @(
    "D:\Projects\desklens\apps\desktop\src-tauri\icons",
    "D:\Projects\desklens\apps\android\src-tauri\icons"
)
foreach ($d in $tauriIconDirs) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}

$androidResDir = "D:\Projects\desklens\apps\android\src-tauri\gen\android\app\src\main\res"

function New-RoundedRectPath([float]$x, [float]$y, [float]$w, [float]$h, [float]$r) {
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = $r * 2.0
    $path.AddArc($x, $y, $d, $d, 180, 90)
    $path.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $path.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
    $path.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    return $path
}

function New-DeskLensBitmap([int]$size, [string]$mode = "squircle") {
    $bmp = New-Object System.Drawing.Bitmap($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)

    $cx = $size * 0.5
    $cy = $size * 0.5

    if ($mode -ne "foreground") {
        $pad = if ($mode -eq "round") { [float]($size * 0.04) } else { [float]($size * 0.05) }
        $rectSize = [float]($size - $pad * 2.0)

        $bgPath = if ($mode -eq "round") {
            $p = New-Object System.Drawing.Drawing2D.GraphicsPath
            $p.AddEllipse($pad, $pad, $rectSize, $rectSize)
            $p
        } else {
            New-RoundedRectPath $pad $pad $rectSize $rectSize ([float]($size * 0.22))
        }

        $bgBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
            (New-Object System.Drawing.PointF(0, 0)),
            (New-Object System.Drawing.PointF(0, $size)),
            ([System.Drawing.Color]::FromArgb(255, 18, 25, 38)),
            ([System.Drawing.Color]::FromArgb(255, 11, 15, 23))
        )
        $g.FillPath($bgBrush, $bgPath)

        # Crisp low-contrast hairline frame matching UI --border-strong
        $framePen = New-Object System.Drawing.Pen(([System.Drawing.Color]::FromArgb(255, 42, 54, 75)), [Math]::Max(1.0, $size * 0.022))
        $g.DrawPath($framePen, $bgPath)

        $framePen.Dispose()
        $bgBrush.Dispose()
        $bgPath.Dispose()
    }

    # Scale lens inside 66/108 adaptive safe zone when rendering foreground
    $scale = if ($mode -eq "foreground") { 0.58 } else { 1.0 }

    # Subtle inner aperture bezel
    $bezelR = $size * 0.30 * $scale
    $bezelBrush = New-Object System.Drawing.SolidBrush(([System.Drawing.Color]::FromArgb(255, 20, 28, 42)))
    $g.FillEllipse($bezelBrush, [float]($cx - $bezelR), [float]($cy - $bezelR), [float]($bezelR * 2), [float]($bezelR * 2))

    # Precision outer lens ring (muted slate-silver)
    $ringR = $size * 0.28 * $scale
    $ringWidth = [Math]::Max(1.5, $size * 0.048 * $scale)
    $ringPen = New-Object System.Drawing.Pen(([System.Drawing.Color]::FromArgb(255, 148, 163, 184)), $ringWidth)
    $g.DrawEllipse($ringPen, [float]($cx - $ringR), [float]($cy - $ringR), [float]($ringR * 2), [float]($ringR * 2))

    # Fine inner dark gap ring
    $gapR = $size * 0.20 * $scale
    $gapPen = New-Object System.Drawing.Pen(([System.Drawing.Color]::FromArgb(255, 11, 15, 23)), [Math]::Max(1.0, $size * 0.025 * $scale))
    $g.DrawEllipse($gapPen, [float]($cx - $gapR), [float]($cy - $gapR), [float]($gapR * 2), [float]($gapR * 2))

    # Cobalt optical core matching UI --accent (#3B82F6)
    $irisR = $size * 0.145 * $scale
    $irisBrush = New-Object System.Drawing.SolidBrush(([System.Drawing.Color]::FromArgb(255, 59, 130, 246)))
    $g.FillEllipse($irisBrush, [float]($cx - $irisR), [float]($cy - $irisR), [float]($irisR * 2), [float]($irisR * 2))

    # Minimal specular glint
    $glintR = $size * 0.038 * $scale
    $glintBrush = New-Object System.Drawing.SolidBrush(([System.Drawing.Color]::FromArgb(235, 248, 250, 252)))
    $g.FillEllipse($glintBrush, [float]($cx - $irisR * 0.48 - $glintR), [float]($cy - $irisR * 0.48 - $glintR), [float]($glintR * 2), [float]($glintR * 2))

    $glintBrush.Dispose()
    $irisBrush.Dispose()
    $gapPen.Dispose()
    $ringPen.Dispose()
    $bezelBrush.Dispose()
    $g.Dispose()
    return $bmp
}

function Save-Ico([string]$icoPath) {
    $sizes = @(16, 32, 48, 64, 128, 256)
    $pngs = @()
    foreach ($s in $sizes) {
        $bmp = New-DeskLensBitmap $s "squircle"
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

foreach ($dir in $tauriIconDirs) {
    $specs = @{
        "icon.png"      = 512
        "128x128@2x.png"= 256
        "128x128.png"   = 128
        "32x32.png"     = 32
    }
    foreach ($kv in $specs.GetEnumerator()) {
        $bmp = New-DeskLensBitmap $kv.Value "squircle"
        $bmp.Save((Join-Path $dir $kv.Key), [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
    }
    Save-Ico (Join-Path $dir "icon.ico")
}

$androidDensities = @{
    "mipmap-mdpi"    = @{ legacy = 48;  fg = 108 }
    "mipmap-hdpi"    = @{ legacy = 72;  fg = 162 }
    "mipmap-xhdpi"   = @{ legacy = 96;  fg = 216 }
    "mipmap-xxhdpi"  = @{ legacy = 144; fg = 324 }
    "mipmap-xxxhdpi" = @{ legacy = 192; fg = 432 }
}

foreach ($kv in $androidDensities.GetEnumerator()) {
    $dir = Join-Path $androidResDir $kv.Key
    New-Item -ItemType Directory -Force -Path $dir | Out-Null

    $legacyBmp = New-DeskLensBitmap $kv.Value.legacy "squircle"
    $legacyBmp.Save((Join-Path $dir "ic_launcher.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $legacyBmp.Dispose()

    $roundBmp = New-DeskLensBitmap $kv.Value.legacy "round"
    $roundBmp.Save((Join-Path $dir "ic_launcher_round.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $roundBmp.Dispose()

    $fgBmp = New-DeskLensBitmap $kv.Value.fg "foreground"
    $fgBmp.Save((Join-Path $dir "ic_launcher_foreground.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $fgBmp.Dispose()
}

Write-Output "Generated DeskLens minimalist icons for Desktop and Android."
