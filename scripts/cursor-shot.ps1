param([int]$X = 1500, [int]$Y = 800, [string]$Out = "artifacts\tmp\cursor-shot.png", [int]$Size = 240)
# 把指针移到 ($X, $Y)，等 VMware 换上客体光标，截下指针周围 $Size 见方并画上当前系统光标，再把指针移回。
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class CursorShot {
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X; public int Y; }
    [StructLayout(LayoutKind.Sequential)] public struct CURSORINFO { public int cbSize; public int flags; public IntPtr hCursor; public POINT pt; }
    [StructLayout(LayoutKind.Sequential)] public struct ICONINFO { public bool fIcon; public int xHotspot; public int yHotspot; public IntPtr hbmMask; public IntPtr hbmColor; }
    [DllImport("user32.dll")] public static extern bool GetCursorInfo(ref CURSORINFO info);
    [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern bool GetIconInfo(IntPtr icon, out ICONINFO info);
    [DllImport("user32.dll")] public static extern bool DrawIconEx(IntPtr hdc, int x, int y, IntPtr icon, int w, int h, int step, IntPtr brush, int flags);
    [DllImport("gdi32.dll")] public static extern bool DeleteObject(IntPtr o);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
}
"@
[CursorShot]::SetProcessDPIAware() | Out-Null
$saved = New-Object CursorShot+POINT
[CursorShot]::GetCursorPos([ref]$saved) | Out-Null
try {
    [CursorShot]::SetCursorPos($X - 3, $Y - 3) | Out-Null
    Start-Sleep -Milliseconds 150
    [CursorShot]::SetCursorPos($X, $Y) | Out-Null
    Start-Sleep -Milliseconds 700
    $info = New-Object CursorShot+CURSORINFO
    $info.cbSize = [Runtime.InteropServices.Marshal]::SizeOf($info)
    [CursorShot]::GetCursorInfo([ref]$info) | Out-Null
    $ii = New-Object CursorShot+ICONINFO
    [CursorShot]::GetIconInfo($info.hCursor, [ref]$ii) | Out-Null
    $left = $info.pt.X - [int]($Size / 2); $top = $info.pt.Y - [int]($Size / 2)
    $bmp = New-Object System.Drawing.Bitmap $Size, $Size
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($left, $top, 0, 0, $bmp.Size)
    $hdc = $g.GetHdc()
    [CursorShot]::DrawIconEx($hdc, $info.pt.X - $ii.xHotspot - $left, $info.pt.Y - $ii.yHotspot - $top, $info.hCursor, 0, 0, 0, [IntPtr]::Zero, 3) | Out-Null
    $g.ReleaseHdc($hdc)
    $bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
    "cursor flags {0} handle 0x{1:x} at ({2}, {3}) hot ({4}, {5}) -> {6}" -f $info.flags, $info.hCursor.ToInt64(), $info.pt.X, $info.pt.Y, $ii.xHotspot, $ii.yHotspot, $Out
    if ($ii.hbmMask -ne [IntPtr]::Zero) { [CursorShot]::DeleteObject($ii.hbmMask) | Out-Null }
    if ($ii.hbmColor -ne [IntPtr]::Zero) { [CursorShot]::DeleteObject($ii.hbmColor) | Out-Null }
    $g.Dispose(); $bmp.Dispose()
} finally {
    [CursorShot]::SetCursorPos($saved.X, $saved.Y) | Out-Null
}
