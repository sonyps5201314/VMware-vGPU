# VMware Workstation 自带 VNC 的最小客户端：给安装中的虚拟机发按键、存截图。只连 127.0.0.1、无密码
# （scripts\new-vm.ps1 -VncPort 打开的那种）。
#
# VMware 按"不按 Shift 时的扫描码"翻译 keysym：发 'A' 得到 a、发 '_' 得到 -。所以要输入上档字符时，
# 先按下 Shift 再发它的下档 keysym（美式键盘布局）。macOS 的 Command 是 Super_L。

$script:Keysym = @{
    'Return' = 0xff0d; 'Enter' = 0xff0d; 'Tab' = 0xff09; 'Escape' = 0xff1b; 'BackSpace' = 0xff08
    'Left' = 0xff51; 'Up' = 0xff52; 'Right' = 0xff53; 'Down' = 0xff54; 'Space' = 0x20
    'Home' = 0xff50; 'End' = 0xff57; 'Delete' = 0xffff
    'F1' = 0xffbe; 'F2' = 0xffbf; 'F3' = 0xffc0; 'F4' = 0xffc1; 'F5' = 0xffc2; 'F6' = 0xffc3
    'F7' = 0xffc4; 'F8' = 0xffc5; 'F9' = 0xffc6; 'F10' = 0xffc7; 'F11' = 0xffc8; 'F12' = 0xffc9
    'ctrl' = 0xffe3; 'shift' = 0xffe1; 'alt' = 0xffe9; 'cmd' = 0xffeb
}
$script:Upper = '~!@#$%^&*()_+{}|:"<>?'
$script:Lower = '`1234567890-=[]\;'',./'

function Read-VncBytes($s, [int]$n) {
    $b = [byte[]]::new($n); $o = 0
    while ($o -lt $n) {
        $r = $s.Read($b, $o, $n - $o)
        if ($r -le 0) { throw 'VNC 服务器断开了连接' }
        $o += $r
    }
    , $b
}

function ConvertFrom-BE([byte[]]$b, [int]$o, [int]$n) {
    $v = [uint64]0
    for ($i = 0; $i -lt $n; $i++) { $v = ($v -shl 8) -bor $b[$o + $i] }
    $v
}

function Connect-Vnc {
    param([Parameter(Mandatory)] [int]$Port, [int]$TimeoutSeconds = 30)
    $c = [Net.Sockets.TcpClient]::new()
    $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
    while ($true) {
        try { $c.Connect('127.0.0.1', $Port); break } catch {
            if ([DateTime]::UtcNow -gt $deadline) { throw "连不上 127.0.0.1:$Port 的 VNC：$($_.Exception.Message)" }
            Start-Sleep -Milliseconds 500
        }
    }
    $c.NoDelay = $true
    $s = $c.GetStream(); $s.ReadTimeout = 30000
    $null = Read-VncBytes $s 12
    $s.Write([Text.Encoding]::ASCII.GetBytes("RFB 003.008`n"), 0, 12)
    $n = (Read-VncBytes $s 1)[0]
    if ($n -eq 0) {
        $len = ConvertFrom-BE (Read-VncBytes $s 4) 0 4
        throw "VNC 拒绝：$([Text.Encoding]::UTF8.GetString((Read-VncBytes $s $len)))"
    }
    $types = Read-VncBytes $s $n
    if ($types -notcontains 1) { throw "VNC 要求认证（$($types -join ',')）：new-vm.ps1 打开的 VNC 不设密码" }
    $s.WriteByte(1)
    if ((ConvertFrom-BE (Read-VncBytes $s 4) 0 4) -ne 0) { throw 'VNC 认证失败' }
    $s.WriteByte(1)
    $init = Read-VncBytes $s 24
    $w = [int](ConvertFrom-BE $init 0 2); $h = [int](ConvertFrom-BE $init 2 2)
    $null = Read-VncBytes $s ([int](ConvertFrom-BE $init 20 4))
    # 32 位、深度 24、小端、真彩色，内存里是 B G R X；只要原始编码，外加 DesktopSize 伪编码（-223）：客体换分辨率
    # （如登录后换成该账户的显示设置）时服务器先告诉新尺寸，不然它不回按旧尺寸发的请求。
    [byte[]]$pf = 0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0
    $s.Write($pf, 0, $pf.Length)
    [byte[]]$enc = 2, 0, 0, 2, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0x21
    $s.Write($enc, 0, $enc.Length)
    [pscustomobject]@{ Client = $c; Stream = $s; Width = $w; Height = $h }
}

function Close-Vnc($Vnc) { if ($Vnc) { $Vnc.Client.Dispose() } }

function Send-VncKey($Vnc, [uint32]$Sym, [bool]$Down) {
    [byte[]]$m = 4, [byte]$Down, 0, 0, (($Sym -shr 24) -band 255), (($Sym -shr 16) -band 255), (($Sym -shr 8) -band 255), ($Sym -band 255)
    $Vnc.Stream.Write($m, 0, 8)
}

function Send-VncPress($Vnc, [uint32]$Sym, [uint32[]]$Mods = @(), [int]$HoldMs = 30) {
    foreach ($m in $Mods) { Send-VncKey $Vnc $m $true }
    Send-VncKey $Vnc $Sym $true; Start-Sleep -Milliseconds $HoldMs; Send-VncKey $Vnc $Sym $false
    [array]::Reverse($Mods); foreach ($m in $Mods) { Send-VncKey $Vnc $m $false }
    Start-Sleep -Milliseconds 40
}

# 'shift+cmd+t'、'Return'、'ctrl+c' 这样的组合键。固件（OpenCore 的选单）轮询键盘，按键要按住约 300 ms
# 才收得到（-HoldMs 300）；macOS 里 30 ms 就够。
function Send-VncChord($Vnc, [string]$Chord, [int]$HoldMs = 30) {
    $parts = $Chord -split '\+'
    $k = $parts[-1]
    $sym = if ($script:Keysym.ContainsKey($k)) { $script:Keysym[$k] } elseif ($k.Length -eq 1) { [uint32][char]$k.ToLower() } else { throw "不认识的键 $k" }
    $mods = @($parts[0..($parts.Count - 2)] | Where-Object { $_ -ne $k } | ForEach-Object { $script:Keysym[$_] })
    if ($parts.Count -eq 1) { $mods = @() }
    Send-VncPress $Vnc $sym $mods $HoldMs
}

# 按美式键盘输入 ASCII 文本（上档字符显式按 Shift）
function Send-VncText($Vnc, [string]$Text) {
    foreach ($ch in $Text.ToCharArray()) {
        $i = $script:Upper.IndexOf($ch)
        if ($i -ge 0) { Send-VncPress $Vnc ([uint32]$script:Lower[$i]) @($script:Keysym.shift) }
        elseif ($ch -cmatch '[A-Z]') { Send-VncPress $Vnc ([uint32][char]([string]$ch).ToLower()) @($script:Keysym.shift) }
        elseif ($ch -eq "`n") { Send-VncPress $Vnc $script:Keysym.Return }
        elseif ([int]$ch -ge 32 -and [int]$ch -lt 127) { Send-VncPress $Vnc ([uint32]$ch) }
        else { throw "只能输入 ASCII：$ch" }
    }
}

# 鼠标：VMware 的 VNC 用绝对坐标（帧缓冲的像素），客体里就是 USB 指点设备的真实事件。
# 按钮掩码：1 左键，4 右键，8 滚轮上，16 滚轮下。
function Send-VncPointer($Vnc, [int]$X, [int]$Y, [int]$Buttons = 0) {
    [byte[]]$m = 5, $Buttons, ($X -shr 8), ($X -band 255), ($Y -shr 8), ($Y -band 255)
    $Vnc.Stream.Write($m, 0, 6)
}

# 移过去、停一下、左键按下 $HoldMs 毫秒再松开
function Send-VncClick($Vnc, [int]$X, [int]$Y, [int]$HoldMs = 120) {
    Send-VncPointer $Vnc $X $Y 0
    Start-Sleep -Milliseconds 250
    Send-VncPointer $Vnc $X $Y 1
    Start-Sleep -Milliseconds $HoldMs
    Send-VncPointer $Vnc $X $Y 0
    Start-Sleep -Milliseconds 150
}

# 在 ($X,$Y) 处滚轮滚 $Clicks 格（正数向下）
function Send-VncScroll($Vnc, [int]$X, [int]$Y, [int]$Clicks) {
    $mask = if ($Clicks -gt 0) { 16 } else { 8 }
    Send-VncPointer $Vnc $X $Y 0
    for ($i = 0; $i -lt [math]::Abs($Clicks); $i++) {
        Send-VncPointer $Vnc $X $Y $mask; Start-Sleep -Milliseconds 30
        Send-VncPointer $Vnc $X $Y 0; Start-Sleep -Milliseconds 30
    }
}

# 取一帧整屏，存成 24 位 BMP（出错时留给用户看）
function Save-VncScreen($Vnc, [string]$Path) {
    $s = $Vnc.Stream; $w = $Vnc.Width; $h = $Vnc.Height
    # 帧缓冲跟着连接走、累积每次的更新：VMware 对整屏请求也可能分几批、只发一部分矩形
    if (-not $Vnc.PSObject.Properties['Fb'] -or $Vnc.Fb.Length -ne $w * $h * 4) {
        $Vnc | Add-Member -Force -NotePropertyName Fb -NotePropertyValue ([byte[]]::new($w * $h * 4))
    }
    $request = {
        [byte[]]$req = 3, 0, 0, 0, 0, 0, ($w -shr 8), ($w -band 255), ($h -shr 8), ($h -band 255)
        $s.Write($req, 0, $req.Length)
    }
    & $request
    # 收到的矩形面积够一整屏就停；不够时等到 2 秒内没有新数据（再总共不超过 15 秒）
    $got = 0L
    $quiet = [DateTime]::UtcNow.AddSeconds(2); $deadline = [DateTime]::UtcNow.AddSeconds(15)
    while ($got -lt [long]$w * $h) {
        if (-not $s.DataAvailable) {
            $now = [DateTime]::UtcNow
            if ($now -gt $quiet -or $now -gt $deadline) { break }
            Start-Sleep -Milliseconds 20
            continue
        }
        $t = (Read-VncBytes $s 1)[0]
        switch ($t) {
            0 {
                $hdr = Read-VncBytes $s 3
                $nr = [int](ConvertFrom-BE $hdr 1 2)
                $resized = $false
                for ($r = 0; $r -lt $nr; $r++) {
                    $rh = Read-VncBytes $s 12
                    $x = [int](ConvertFrom-BE $rh 0 2); $y = [int](ConvertFrom-BE $rh 2 2)
                    $rw = [int](ConvertFrom-BE $rh 4 2); $rr = [int](ConvertFrom-BE $rh 6 2)
                    $e = [int64](ConvertFrom-BE $rh 8 4); if ($e -ge 2147483648) { $e -= 4294967296 }
                    if ($e -eq -223) {
                        # 换了分辨率：之后的矩形按新尺寸
                        $w = $rw; $h = $rr; $Vnc.Width = $w; $Vnc.Height = $h
                        $Vnc.Fb = [byte[]]::new($w * $h * 4); $got = 0L; $resized = $true
                    } elseif ($e -ne 0) {
                        throw "VNC 编码 $e"
                    } else {
                        $data = Read-VncBytes $s ($rw * $rr * 4)
                        for ($row = 0; $row -lt $rr; $row++) {
                            [Array]::Copy($data, $row * $rw * 4, $Vnc.Fb, (($y + $row) * $w + $x) * 4, $rw * 4)
                        }
                        $got += [long]$rw * $rr
                    }
                }
                if ($resized) { & $request }
            }
            2 { }
            3 { $null = Read-VncBytes $s 3; $len = ConvertFrom-BE (Read-VncBytes $s 4) 0 4; $null = Read-VncBytes $s $len }
            default { throw "VNC 消息 $t" }
        }
        $quiet = [DateTime]::UtcNow.AddSeconds(2)
    }
    $Vnc | Add-Member -Force -NotePropertyName LastCoverage -NotePropertyValue ([math]::Round($got / ([double]$w * $h), 3))
    $fb = $Vnc.Fb
    $stride = (($w * 3 + 3) -band -4)
    $bmp = [byte[]]::new(54 + $stride * $h)
    $bw = [IO.BinaryWriter]::new([IO.MemoryStream]::new($bmp))
    $bw.Write([byte[]][char[]]'BM'); $bw.Write([int]$bmp.Length); $bw.Write([int]0); $bw.Write([int]54)
    $bw.Write([int]40); $bw.Write([int]$w); $bw.Write([int]$h); $bw.Write([int16]1); $bw.Write([int16]24)
    $bw.Write([int]0); $bw.Write([int]($stride * $h)); $bw.Write([int]2835); $bw.Write([int]2835); $bw.Write([int]0); $bw.Write([int]0)
    for ($y = 0; $y -lt $h; $y++) {
        $src = ($h - 1 - $y) * $w * 4; $dst = 54 + $y * $stride
        for ($x = 0; $x -lt $w; $x++) {
            $bmp[$dst + $x * 3] = $fb[$src + $x * 4]
            $bmp[$dst + $x * 3 + 1] = $fb[$src + $x * 4 + 1]
            $bmp[$dst + $x * 3 + 2] = $fb[$src + $x * 4 + 2]
        }
    }
    [IO.File]::WriteAllBytes($Path, $bmp)
}

Export-ModuleMember -Function Connect-Vnc, Close-Vnc, Send-VncChord, Send-VncText, Save-VncScreen, Send-VncPointer, Send-VncClick, Send-VncScroll
