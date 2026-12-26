Add-Type -AssemblyName System.Drawing

function New-RoundedRectPath([float]$x, [float]$y, [float]$w, [float]$h, [float]$r) {
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = $r * 2
    $path.AddArc($x, $y, $d, $d, 180, 90)
    $path.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $path.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
    $path.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    return $path
}

function Write-IcoFromBitmaps([System.Drawing.Bitmap[]]$bitmaps, [string]$outPath) {
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)

    # ICONDIR header
    $bw.Write([uint16]0)
    $bw.Write([uint16]1)
    $bw.Write([uint16]$bitmaps.Count)

    $pngStreams = @()
    foreach ($bmp in $bitmaps) {
        $pms = New-Object System.IO.MemoryStream
        $bmp.Save($pms, [System.Drawing.Imaging.ImageFormat]::Png)
        $pngStreams += ,$pms.ToArray()
        $pms.Dispose()
    }

    $offset = 6 + (16 * $bitmaps.Count)
    for ($i = 0; $i -lt $bitmaps.Count; $i++) {
        $bmp = $bitmaps[$i]
        $data = $pngStreams[$i]
        $wByte = if ($bmp.Width -ge 256) { [byte]0 } else { [byte]$bmp.Width }
        $hByte = if ($bmp.Height -ge 256) { [byte]0 } else { [byte]$bmp.Height }
        $bw.Write($wByte)
        $bw.Write($hByte)
        $bw.Write([byte]0)
        $bw.Write([byte]0)
        $bw.Write([uint16]1)
        $bw.Write([uint16]32)
        $bw.Write([uint32]$data.Length)
        $bw.Write([uint32]$offset)
        $offset += $data.Length
    }

    foreach ($data in $pngStreams) {
        $bw.Write($data)
    }

    [System.IO.File]::WriteAllBytes($outPath, $ms.ToArray())
    $bw.Dispose()
    $ms.Dispose()
}

function Render-Icon([string]$kind, [int]$size) {
    $bmp = New-Object System.Drawing.Bitmap($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.Clear([System.Drawing.Color]::Transparent)

    $s = $size / 256.0
    $pad = 12 * $s
    $box = 232 * $s
    $bgPath = New-RoundedRectPath $pad $pad $box $box (48 * $s)

    if ($kind -eq "driver") {
        $bgBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
            [System.Drawing.PointF]::new(0, 0),
            [System.Drawing.PointF]::new($size, $size),
            [System.Drawing.Color]::FromArgb(255, 22, 34, 24),
            [System.Drawing.Color]::FromArgb(255, 16, 124, 16)
        )
        $g.FillPath($bgBrush, $bgPath)
        $borderPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(255, 80, 235, 100), (6 * $s))
        $g.DrawPath($borderPen, $bgPath)

        # Classic controller silhouette
        $ctrlBrush = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(245, 24, 26, 32))
        $g.FillEllipse($ctrlBrush, (36 * $s), (76 * $s), (78 * $s), (114 * $s))
        $g.FillEllipse($ctrlBrush, (142 * $s), (76 * $s), (78 * $s), (114 * $s))
        $g.FillRectangle($ctrlBrush, (75 * $s), (76 * $s), (106 * $s), (82 * $s))

        # Xbox Jewel
        $jewelBrush = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 58, 225, 80))
        $g.FillEllipse($jewelBrush, (106 * $s), (84 * $s), (44 * $s), (44 * $s))
        $xPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(255, 20, 28, 22), (6 * $s))
        $xPen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
        $xPen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
        $g.DrawLine($xPen, (118 * $s), (96 * $s), (138 * $s), (116 * $s))
        $g.DrawLine($xPen, (138 * $s), (96 * $s), (118 * $s), (116 * $s))

        # Stick & ABXY hint
        $dotBrush = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 190, 240, 200))
        $g.FillEllipse($dotBrush, (58 * $s), (104 * $s), (26 * $s), (26 * $s))
        $g.FillEllipse($dotBrush, (172 * $s), (104 * $s), (26 * $s), (26 * $s))
    }
    elseif ($kind -eq "tester") {
        $bgBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
            [System.Drawing.PointF]::new(0, 0),
            [System.Drawing.PointF]::new($size, $size),
            [System.Drawing.Color]::FromArgb(255, 24, 30, 48),
            [System.Drawing.Color]::FromArgb(255, 25, 95, 165)
        )
        $g.FillPath($bgBrush, $bgPath)
        $borderPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(255, 90, 185, 255), (6 * $s))
        $g.DrawPath($borderPen, $bgPath)

        # ABXY 4 colored circles
        $bA = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 65, 235, 95))
        $bB = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 245, 75, 75))
        $bX = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 70, 165, 255))
        $bY = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 255, 220, 50))
        $g.FillEllipse($bY, (108 * $s), (52 * $s), (40 * $s), (40 * $s))
        $g.FillEllipse($bA, (108 * $s), (164 * $s), (40 * $s), (40 * $s))
        $g.FillEllipse($bX, (52 * $s), (108 * $s), (40 * $s), (40 * $s))
        $g.FillEllipse($bB, (164 * $s), (108 * $s), (40 * $s), (40 * $s))
    }
    elseif ($kind -eq "installer") {
        $bgBrush = New-Object System.Drawing.Drawing2D.LinearGradientBrush(
            [System.Drawing.PointF]::new(0, 0),
            [System.Drawing.PointF]::new($size, $size),
            [System.Drawing.Color]::FromArgb(255, 38, 28, 52),
            [System.Drawing.Color]::FromArgb(255, 16, 130, 110)
        )
        $g.FillPath($bgBrush, $bgPath)
        $borderPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(255, 80, 230, 195), (6 * $s))
        $g.DrawPath($borderPen, $bgPath)

        # Install down arrow + base tray
        $arrBrush = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 235, 250, 245))
        $g.FillRectangle($arrBrush, (112 * $s), (52 * $s), (32 * $s), (76 * $s))
        $pts = @(
            [System.Drawing.PointF]::new((80 * $s), (120 * $s)),
            [System.Drawing.PointF]::new((176 * $s), (120 * $s)),
            [System.Drawing.PointF]::new((128 * $s), (170 * $s))
        )
        $g.FillPolygon($arrBrush, $pts)
        $g.FillRectangle($arrBrush, (64 * $s), (186 * $s), (128 * $s), (18 * $s))
    }

    $g.Dispose()
    return $bmp
}

$outDir = $PSScriptRoot
$sizes = @(16, 32, 48, 256)
foreach ($kind in @("driver", "tester", "installer")) {
    $bmps = @()
    foreach ($sz in $sizes) {
        $bmps += Render-Icon $kind $sz
    }
    $icoPath = Join-Path $outDir "$kind.ico"
    Write-IcoFromBitmaps $bmps $icoPath
    foreach ($b in $bmps) { $b.Dispose() }
    Write-Host "[OK] Gerado $icoPath" -ForegroundColor Green
}
