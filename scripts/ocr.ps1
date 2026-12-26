# 用 Windows 自带的 OCR（Windows.Media.Ocr）认图片里的文字，把每一行与它的位置写成 JSON。
# scripts\kext-approval.psm1 用它在虚拟机的 VNC 截图里找按钮。WinRT 只有 Windows PowerShell 5.1 能直接调，
# 所以由 powershell.exe 运行：
#
#   powershell.exe -NoProfile -File scripts\ocr.ps1 -Image <.bmp/.png> -Out <.json> [-Language zh-Hans-CN] [-Scale 2]
#
#   -Language  OCR 语言（BCP-47）；装了的里没有就用系统用户语言里第一个有的。中文引擎也认拉丁字母
#   -Scale     先放大几倍再认（界面字小，放大后准得多）；输出的坐标仍是原图的像素
# 输出：{ language, width, height, lines: [ { text, x, y, w, h } ] }，text 已去掉词间空格（中文按字分词）。
param(
    [Parameter(Mandatory)] [string]$Image,
    [Parameter(Mandatory)] [string]$Out,
    [string]$Language = 'zh-Hans-CN',
    [ValidateRange(1, 4)] [int]$Scale = 2
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Runtime.WindowsRuntime
$null = [Windows.Storage.StorageFile, Windows.Storage, ContentType = WindowsRuntime]
$null = [Windows.Media.Ocr.OcrEngine, Windows.Foundation, ContentType = WindowsRuntime]
$null = [Windows.Graphics.Imaging.BitmapDecoder, Windows.Graphics, ContentType = WindowsRuntime]
$null = [Windows.Globalization.Language, Windows.Globalization, ContentType = WindowsRuntime]

$asTask = [System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
} | Select-Object -First 1
function Wait-Op($op, [Type]$type) {
    $t = $asTask.MakeGenericMethod($type).Invoke($null, @($op))
    $t.Wait()
    $t.Result
}

$engine = $null
$avail = @([Windows.Media.Ocr.OcrEngine]::AvailableRecognizerLanguages | ForEach-Object { $_.LanguageTag })
if ($avail -contains $Language) { $engine = [Windows.Media.Ocr.OcrEngine]::TryCreateFromLanguage([Windows.Globalization.Language]::new($Language)) }
if (-not $engine) { $engine = [Windows.Media.Ocr.OcrEngine]::TryCreateFromUserProfileLanguages() }
if (-not $engine) { throw "没有可用的 OCR 语言（已装：$($avail -join ', ')）：在 Windows 设置的语言里加装带 OCR 的语言包" }

$file = Wait-Op ([Windows.Storage.StorageFile]::GetFileFromPathAsync((Resolve-Path $Image).Path)) ([Windows.Storage.StorageFile])
$stream = Wait-Op ($file.OpenAsync([Windows.Storage.FileAccessMode]::Read)) ([Windows.Storage.Streams.IRandomAccessStream])
try {
    $decoder = Wait-Op ([Windows.Graphics.Imaging.BitmapDecoder]::CreateAsync($stream)) ([Windows.Graphics.Imaging.BitmapDecoder])
    $w = [int]$decoder.PixelWidth; $h = [int]$decoder.PixelHeight
    $max = [Windows.Media.Ocr.OcrEngine]::MaxImageDimension
    while ($Scale -gt 1 -and [math]::Max($w, $h) * $Scale -gt $max) { $Scale-- }
    $tf = [Windows.Graphics.Imaging.BitmapTransform]::new()
    $tf.ScaledWidth = [uint32]($w * $Scale); $tf.ScaledHeight = [uint32]($h * $Scale)
    $tf.InterpolationMode = [Windows.Graphics.Imaging.BitmapInterpolationMode]::Fant
    $bmp = Wait-Op ($decoder.GetSoftwareBitmapAsync([Windows.Graphics.Imaging.BitmapPixelFormat]::Bgra8,
        [Windows.Graphics.Imaging.BitmapAlphaMode]::Premultiplied, $tf,
        [Windows.Graphics.Imaging.ExifOrientationMode]::IgnoreExifOrientation,
        [Windows.Graphics.Imaging.ColorManagementMode]::DoNotColorManage)) ([Windows.Graphics.Imaging.SoftwareBitmap])
    $res = Wait-Op ($engine.RecognizeAsync($bmp)) ([Windows.Media.Ocr.OcrResult])
} finally { $stream.Dispose() }

$lines = foreach ($l in $res.Lines) {
    $x0 = [double]::MaxValue; $y0 = [double]::MaxValue; $x1 = 0.0; $y1 = 0.0
    foreach ($wd in $l.Words) {
        $r = $wd.BoundingRect
        $x0 = [math]::Min($x0, $r.X); $y0 = [math]::Min($y0, $r.Y)
        $x1 = [math]::Max($x1, $r.X + $r.Width); $y1 = [math]::Max($y1, $r.Y + $r.Height)
    }
    [ordered]@{
        text = (($l.Words | ForEach-Object { $_.Text }) -join ' ') -replace '(?<=[^\x00-\x7f]) (?=[^\x00-\x7f])', ''
        x = [int]($x0 / $Scale); y = [int]($y0 / $Scale)
        w = [int](($x1 - $x0) / $Scale); h = [int](($y1 - $y0) / $Scale)
    }
}
$json = [ordered]@{ language = $engine.RecognizerLanguage.LanguageTag; width = $w; height = $h; lines = @($lines) } |
    ConvertTo-Json -Depth 4
[IO.File]::WriteAllText($Out, $json, [Text.UTF8Encoding]::new($false))
