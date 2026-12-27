# 在虚拟机里批准一个第三方 kext（Tahoe 下进 AuxKC 的 kext 必须在"系统设置 > 隐私与安全性"里点一次"允许"，
# csr-active-config、手写 UAKL 都绕不过，见 evidence/2026-12-26/opencore-e1000e）。宿主经 vmx 自带的 VNC 操作：
# VNC 的键盘鼠标在客体里就是 USB 设备的真实输入。按钮的位置靠 Windows 自带的 OCR 从截图里找（scripts\ocr.ps1），
# 不靠固定坐标；成没成以客体的 /var/db/SystemPolicyConfiguration/UAKL.plist 里有没有该 kext 的 cdhash 为准
# （syspolicyd 只在真正批准后写它）。
#
# 前提：虚拟机开到了登录窗口或桌面（登录窗口、锁屏时经 VNC 输密码登录），宿主能经 ssh 登录该账户（-SshConfig 里的
# Host vm），vmx 开着 VNC。密码只经 ssh 的标准输入给 sudo、经 VNC 输入到客体，不写文件、不上命令行。
#
#   Invoke-KextApproval -SshConfig <...\ssh\config> -VncPort 5971 -Password <SecureString> [-Kext /Library/Extensions/VoodooHDA.kext]
#                       [-Attempts 3] [-ShotDir <失败时留截图的目录>]           → $true 已批准 / $false 没成
#   Show-KextApprovalAlert -Name VoodooHDA [-VmName 名字] [-ShotDir 目录]      → 置顶、闪烁、响铃的提醒窗

Import-Module (Join-Path $PSScriptRoot 'vnc.psm1')
Import-Module (Join-Path $PSScriptRoot 'common.psm1')

# OCR 由 Windows PowerShell 5.1 运行（WinRT 只有它能直接调；开发时本模块可能跑在 PowerShell 7 里）
$script:WinPS = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'

$script:IssuesUrl = 'https://github.com/sonyps5201314/VMware-vGPU/issues'
$script:Words = @{
    Allow = @('允许', 'allow')
    # kmutil load 被拒后弹的"系统扩展已更新/已被阻止"提示框（UserNotificationCenter 的），挡住内容，按钮 OCR 又常认不出
    Alert = @('系统扩展已更新', '系统扩展已被阻止', '签名的系统扩展', 'systemextensionupdated', 'systemextensionblocked')
    # 鉴权框（主要按窗口认，见 $script:WindowJs）：按钮是蓝底白字，OCR 常认不出；正文会断行、个别字认错，取短片段
    Auth = @('修改设置', '允许此操作', '尝试修改你的', 'modifysettings', 'toallowthis', 'tryingtomodify')
    Restart = @('需要重新启动', 'restartrequired', 'restarttouse')
}

function ConvertTo-Norm([string]$t) { ($t -replace '[\s\p{P}\p{S}]', '').ToLowerInvariant() }

# 命令整个作为一个参数交给 ssh（Invoke-Native 按 Windows 的规则转义其中的双引号）；-Stdin 加一个换行写进标准输入。
function Invoke-VmSsh([string]$SshConfig, [string]$Command, [string]$Stdin) {
    $io = @{ StdErr = 'Hide' }
    if ($PSBoundParameters.ContainsKey('Stdin')) { $io.InputText = "$Stdin`n" }
    $out = Invoke-Native ssh @('-F', $SshConfig, '-o', 'BatchMode=yes', 'vm', $Command) @io
    [pscustomobject]@{ Code = $LASTEXITCODE; Out = @($out) }
}

# 截一屏、OCR，返回行（text、x、y、w、h、n = 规范化的文字）。截屏前把指针挪到不挡字的地方。
function Get-ScreenText($Vnc, [string]$Dir, [int]$Step, [string]$OcrLanguage) {
    Send-VncPointer $Vnc ($Vnc.Width - 4) ([int]($Vnc.Height * 0.6)) 0
    Start-Sleep -Milliseconds 600
    $bmp = Join-Path $Dir ("step{0:d2}.bmp" -f $Step)
    $json = [IO.Path]::ChangeExtension($bmp, '.json')
    Save-VncScreen $Vnc $bmp
    $null = Invoke-Native $script:WinPS @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $PSScriptRoot 'ocr.ps1'),
        '-Image', $bmp, '-Out', $json, '-Language', $OcrLanguage)
    if ($LASTEXITCODE -or -not (Test-Path $json)) { throw "OCR 失败（$LASTEXITCODE）" }
    $d = Get-Content -Raw -Encoding utf8 $json | ConvertFrom-Json
    foreach ($l in $d.lines) { $l | Add-Member -NotePropertyName n -NotePropertyValue (ConvertTo-Norm $l.text) -PassThru }
}

# 截图 $Bmp 里 ($X,$Y) 起 $W x $H 的一块放大 4 倍再认（小按钮整屏认常漏），坐标换回整屏的。
function Get-RegionText([string]$Bmp, [int]$X, [int]$Y, [int]$W, [int]$H, [string]$OcrLanguage) {
    Add-Type -AssemblyName System.Drawing
    $img = [Drawing.Bitmap]::FromFile($Bmp)
    try {
        $r = [Drawing.Rectangle]::Intersect([Drawing.Rectangle]::new($X, $Y, $W, $H), [Drawing.Rectangle]::new(0, 0, $img.Width, $img.Height))
        if ($r.Width -le 0 -or $r.Height -le 0) { return }
        $crop = [IO.Path]::ChangeExtension($Bmp, '.crop.bmp')
        $c = $img.Clone($r, $img.PixelFormat)
        try { $c.Save($crop, [Drawing.Imaging.ImageFormat]::Bmp) } finally { $c.Dispose() }
    } finally { $img.Dispose() }
    $json = [IO.Path]::ChangeExtension($crop, '.json')
    $null = Invoke-Native $script:WinPS @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $PSScriptRoot 'ocr.ps1'),
        '-Image', $crop, '-Out', $json, '-Language', $OcrLanguage, '-Scale', '4') -StdErr Hide
    if ($LASTEXITCODE -or -not (Test-Path $json)) { return }
    $d = Get-Content -Raw -Encoding utf8 $json | ConvertFrom-Json
    foreach ($l in $d.lines) {
        $l.x += $r.X; $l.y += $r.Y
        $l | Add-Member -NotePropertyName n -NotePropertyValue (ConvertTo-Norm $l.text) -PassThru
    }
}

function Find-Line($Lines, [string[]]$Words, [switch]$Exact) {
    foreach ($l in $Lines) {
        foreach ($w in $Words) {
            if (($Exact -and $l.n -eq $w) -or (-not $Exact -and $l.n.Contains($w))) { $l; break }
        }
    }
}

function Get-Center($l) { @([int]($l.x + $l.w / 2), [int]($l.y + $l.h / 2)) }

# 系统设置的窗口，经 CGWindowListCopyWindowInfo 取（只要边界和 PID，不用屏幕录制权限；进程名是本地化的，按 PID
# 认）：最大的那个是主窗口；主窗口里面另有一个小窗口就是鉴权框（Tahoe 由系统设置自己画，不是 SecurityAgent），
# 它的字 OCR 常认歪（断行、"密码"认成别的字），按钮是蓝底白字更认不出，所以以窗口为准。
$script:WindowJs = @'
ObjC.import('CoreGraphics');
function run(argv) {
  var pid = parseInt(argv[0]), l = ObjC.deepUnwrap(ObjC.castRefToObject($.CGWindowListCopyWindowInfo(1 | 16, 0)));
  var wins = [], sw = 0;
  l.forEach(function (w) {
    var b = w.kCGWindowBounds;
    if (b.X == 0 && b.Y == 0 && b.Width > sw) sw = b.Width;
    if (w.kCGWindowOwnerPID == pid && w.kCGWindowLayer == 0) wins.push(b);
  });
  if (!wins.length) return '';
  wins.sort(function (a, b) { return b.Width * b.Height - a.Width * a.Height; });
  var m = wins[0];
  var dialog = wins.slice(1).some(function (b) {
    return b.X >= m.X && b.Y >= m.Y && b.X + b.Width <= m.X + m.Width && b.Y + b.Height <= m.Y + m.Height;
  });
  return [m.X, m.Y, m.Width, m.Height, sw, dialog ? 1 : 0].join(' ');
}
'@
# 系统设置主窗口（屏幕的点）、屏幕宽（点）、有没有鉴权框；系统设置没开或取不到就返回 $null。
function Get-SettingsWindow([string]$SshConfig) {
    $r = Invoke-VmSsh $SshConfig 'osascript -l JavaScript - "$(pgrep -x "System Settings" | head -1)" 2>/dev/null' $script:WindowJs
    $n = "$($r.Out | Select-Object -First 1)".Trim() -split ' ' | ForEach-Object { $_ -as [double] }
    if ($n.Count -ne 6 -or $null -in $n -or $n[4] -le 0) { return $null }
    @{ X = $n[0]; Y = $n[1]; W = $n[2]; H = $n[3]; ScreenW = $n[4]; Dialog = $n[5] -eq 1 }
}
# 主窗口内容区里往下滚的点（VNC 画面坐标）：按屏幕的点数和 VNC 画面的像素换算。
function Get-ScrollPoint($Win, $Vnc) {
    if (-not $Win) { return $null }
    $k = $Vnc.Width / $Win.ScreenW
    # 左边约 30% 是侧栏
    @([int](($Win.X + $Win.W * 0.65) * $k), [int](($Win.Y + $Win.H * 0.6) * $k))
}

# 客体的桌面状态：up 已登录且没锁屏 / locked 锁屏 / login 登录窗口 / wait 别的（设置助理、还在开机）
function Get-DesktopState([string]$SshConfig) {
    $cmd = 'u=$(stat -f %Su /dev/console); ' +
           'if [ "$u" = "$(id -un)" ] && pgrep -x Dock > /dev/null; then ' +
           'if ioreg -n Root -d1 -a | grep -A1 CGSSessionScreenIsLocked | grep -q true; then echo locked; else echo up; fi; ' +
           'elif [ "$u" = root ] && pgrep -x loginwindow > /dev/null; then echo login; else echo wait; fi'
    "$((Invoke-VmSsh $SshConfig $cmd).Out | Select-Object -First 1)".Trim()
}

# 登录到桌面（登录窗口、锁屏都经 VNC 输密码），返回成没成。
function Enter-Desktop([string]$SshConfig, [int]$VncPort, [string]$Plain) {
    $deadline = [DateTime]::UtcNow.AddSeconds(240)
    $typed = 0
    while ($true) {
        $st = Get-DesktopState $SshConfig
        if ($st -eq 'up') {
            if ($typed) { Start-Sleep -Seconds 5 }   # 刚登录：等它换成该账户的显示设置
            return $true
        }
        if ([DateTime]::UtcNow -gt $deadline) { return $false }
        if ($st -in 'login', 'locked' -and $typed -lt 3) {
            Start-Sleep -Seconds 5   # 等登录窗口画好
            $v = Connect-Vnc -Port $VncPort
            try {
                Send-VncPointer $v ([int]($v.Width / 2)) ([int]($v.Height / 3)) 0
                Start-Sleep -Milliseconds 1500
                Send-VncText $v "$Plain`n"
            } finally { Close-Vnc $v }
            $typed++
            Write-Host "已在$(if ($st -eq 'login') { '登录窗口' } else { '锁屏' })输入密码"
            # 新账户第一次登录要建钥匙串等，桌面出来得慢
            Start-Sleep -Seconds 15
            continue
        }
        Start-Sleep -Seconds 5
    }
}

function Invoke-KextApproval {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)] [string]$SshConfig,
        [Parameter(Mandatory)] [int]$VncPort,
        [Parameter(Mandatory)] [securestring]$Password,
        [string]$Kext = '/Library/Extensions/VoodooHDA.kext',
        [ValidateRange(1, 10)] [int]$Attempts = 3,
        [string]$OcrLanguage = 'zh-Hans-CN',
        [string]$ShotDir,
        # 每一步的截图都留到 ShotDir（调试用；缺省只在失败时留最后几张）
        [switch]$KeepShots
    )
    $plain = [Net.NetworkCredential]::new('', $Password).Password
    $q = "'" + $Kext.Replace("'", "'\''") + "'"
    $name = [IO.Path]::GetFileNameWithoutExtension($Kext)
    $key = (ConvertTo-Norm $name).Substring(0, [math]::Min(6, $name.Length))
    $r = Invoke-VmSsh $SshConfig "codesign -dvvv $q 2>&1 | sed -n 's/^CDHash=//p'"
    $cdhash = "$($r.Out | Select-Object -First 1)".Trim()
    if ($r.Code -or $cdhash -notmatch '^[0-9a-f]{40}$') { Write-Warning "取不到 $Kext 的 cdhash：$($r.Out -join ' ')"; return $false }
    $approved = { (Invoke-VmSsh $SshConfig "plutil -p /var/db/SystemPolicyConfiguration/UAKL.plist 2>/dev/null | grep -c $cdhash").Out -match '^[1-9]' }
    if (& $approved) { Write-Host "$name 已批准过"; return $true }

    $tmp = Join-Path ([IO.Path]::GetTempPath()) "vgpu-approve-$(Get-Random)"
    New-Item -ItemType Directory -Force $tmp | Out-Null
    $step = 0
    $awake = ''
    try {
        for ($attempt = 1; $attempt -le $Attempts; $attempt++) {
            Write-Host "批准 $name（第 $attempt 次）……"
            try {
                # 登录到桌面才有系统设置可点：停在登录窗口或锁屏时经 VNC 输密码（单个账户时密码框本来就有焦点）
                if (-not (Enter-Desktop $SshConfig $VncPort $plain)) {
                    Write-Warning '登录不到桌面'
                    $step++
                    try { $v = Connect-Vnc -Port $VncPort; try { Save-VncScreen $v (Join-Path $tmp ("step{0:d2}.bmp" -f $step)) } finally { Close-Vnc $v } } catch { }
                    continue
                }
                # 加载一次：被拒后 syspolicyd 生成待批准项（30 分钟内有效），系统设置里才出现"允许"。
                # 屏幕可能已熄灭并锁上（开机后没有输入时很快就熄），先唤醒，批准期间不让它熄。
                $null = Invoke-VmSsh $SshConfig 'killall "System Settings" 2>/dev/null; caffeinate -u -t 1; sleep 1'
                if ($awake -match '^\d+$') { $null = Invoke-VmSsh $SshConfig "kill $awake 2>/dev/null" }
                $awake = "$((Invoke-VmSsh $SshConfig 'nohup caffeinate -d -t 1200 < /dev/null > /dev/null 2>&1 & echo $!').Out | Select-Object -First 1)".Trim()
                $load = Invoke-VmSsh $SshConfig "sudo -S -p '' kmutil load -p $q 2>&1 | tail -1" $plain
                if ((& $approved)) { return $true }
                Write-Verbose "kmutil：$($load.Out -join ' ')"
                $null = Invoke-VmSsh $SshConfig 'open "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension"'
                Start-Sleep -Seconds 4
                # 被拒时弹的提示框挡在系统设置上面：关掉（杀它的进程即可，待批准项在 syspolicyd 里，不受影响）
                $null = Invoke-VmSsh $SshConfig 'killall UserNotificationCenter 2>/dev/null; sleep 1'

                $v = Connect-Vnc -Port $VncPort
                try {
                    $typed = 0; $unlocked = 0; $clicked = $false; $alerts = 0
                    for ($i = 0; $i -lt 16; $i++) {
                        $step++
                        # 锁屏（锁屏上的字太淡，OCR 认不出，问客体）：密码框本来就有焦点，唤醒后直接输
                        if ((Get-DesktopState $SshConfig) -eq 'locked') {
                            Write-Verbose "第 $step 步：锁屏，输密码"
                            if ($unlocked -ge 2) { Write-Warning '解不开锁屏'; break }
                            Send-VncPointer $v ([int]($v.Width / 2)) ([int]($v.Height / 3)) 0
                            Start-Sleep -Milliseconds 1500
                            Send-VncText $v "$plain`n"
                            $unlocked++
                            Start-Sleep -Seconds 4
                            continue
                        }
                        $win = Get-SettingsWindow $SshConfig
                        $lines = @(Get-ScreenText $v $tmp $step $OcrLanguage)
                        Write-Verbose "第 $step 步：认出 $($lines.Count) 行（画面 $($v.Width)x$($v.Height)，本次覆盖 $($v.LastCoverage)）"
                        # 先看是不是已经批准（"需要重新启动才能使用新的系统扩展"）
                        if ((Find-Line $lines $script:Words.Restart) -and (& $approved)) { return $true }
                        # 鉴权框：密码框本来就有焦点（账户名已填），直接输密码回车
                        if (($win -and $win.Dialog) -or (Find-Line $lines $script:Words.Auth)) {
                            Write-Verbose "第 $step 步：鉴权框，输密码（第 $($typed + 1) 次）"
                            if ($typed -ge 2) { break }
                            Send-VncText $v "$plain`n"
                            $typed++
                            Start-Sleep -Seconds 4
                            if (& $approved) { return $true }
                            continue
                        }
                        # 提示框又弹出来了（或刚才没杀到）：再杀一次
                        if ($alerts -lt 3 -and (Find-Line $lines $script:Words.Alert)) {
                            Write-Verbose "第 $step 步：关掉系统扩展提示框"
                            $null = Invoke-VmSsh $SshConfig 'killall UserNotificationCenter 2>/dev/null; sleep 1'
                            $alerts++
                            continue
                        }
                        # 该 kext 那一行右下方的"允许"
                        $allow = $null
                        foreach ($t in @($lines | Where-Object { $_.n.Contains($key) -or $_.n.Contains('identified') })) {
                            $near = { param($ls) Find-Line $ls $script:Words.Allow -Exact |
                                Where-Object { $_.x -gt $t.x -and $_.y -ge $t.y - 12 -and $_.y -le $t.y + 100 } |
                                Sort-Object { $_.y - $t.y } | Select-Object -First 1 }
                            $allow = & $near $lines
                            # 浅灰底的小按钮整屏常认漏：把那一行右下方裁出来放大再认
                            if (-not $allow) {
                                $bmp = Join-Path $tmp ("step{0:d2}.bmp" -f $step)
                                $allow = & $near @(Get-RegionText $bmp $t.x ($t.y - 12) 520 112 $OcrLanguage)
                            }
                            if ($allow) { break }
                        }
                        if ($allow -and -not ($clicked -and $typed)) {
                            $c = Get-Center $allow
                            Write-Verbose "第 $step 步：点「允许」($c)"
                            Send-VncClick $v $c[0] $c[1]
                            $clicked = $true
                            Start-Sleep -Seconds 2
                            continue
                        }
                        # 都没有：在系统设置的内容区往下滚（"安全性"一节在最下面）
                        $p = Get-ScrollPoint $win $v
                        if (-not $p) { $p = @([int]($v.Width / 2), [int]($v.Height / 2)) }
                        Write-Verbose "第 $step 步：没找到要点的，在 ($p) 往下滚"
                        Send-VncScroll $v $p[0] $p[1] 15
                        Start-Sleep -Seconds 1
                    }
                } finally { Close-Vnc $v }
            } catch {
                Write-Warning "第 $attempt 次出错：$($_.Exception.Message)"
            }
            if (& $approved) { return $true }
            Write-Host "第 $attempt 次没有批准成"
        }
        if ($ShotDir) {
            New-Item -ItemType Directory -Force $ShotDir | Out-Null
            Add-Type -AssemblyName System.Drawing
            foreach ($b in Get-ChildItem $tmp -Filter *.bmp | Sort-Object Name | Select-Object -Last 8) {
                $img = [Drawing.Bitmap]::FromFile($b.FullName)
                try { $img.Save((Join-Path $ShotDir ($b.BaseName + '.png')), [Drawing.Imaging.ImageFormat]::Png) } finally { $img.Dispose() }
            }
            Write-Host "最后几步的截图：$ShotDir"
        }
        return $false
    } finally {
        if ($KeepShots -and $ShotDir) {
            New-Item -ItemType Directory -Force $ShotDir | Out-Null
            Get-ChildItem $tmp -Filter 'step??.bmp' | Copy-Item -Destination $ShotDir
        }
        $plain = $null
        if ($awake -match '^\d+$') { $null = Invoke-VmSsh $SshConfig "kill $awake 2>/dev/null" }
        Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
    }
}

# 自动批准失败时提醒用户：置顶窗口、背景闪烁、任务栏闪烁、响铃，直到用户点按钮；没有桌面（CI 等）时只在控制台打印。
function Show-KextApprovalAlert {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)] [string]$Name,
        [string]$VmName = '虚拟机',
        [string]$ShotDir,
        [string]$MacVersion
    )
    $steps = @(
        "自动批准 $Name 没有成功，需要你在 $VmName 里手动批准一次（只需一次）：",
        '  1. 在 VMware Workstation 里打开这台虚拟机的窗口，登录到桌面；',
        '  2. 打开 系统设置 > 隐私与安全性，滚到最下面的"安全性"；',
        "  3. 在 `"来自开发者 Unidentified - $Name 的系统软件…`" 旁点 允许，输入账户密码；",
        '  4. 按提示重新启动虚拟机。',
        '',
        "批准前虚拟机没有声音，其余功能（GPU 加速等）不受影响。",
        "如果自动批准总是失败，欢迎到 $script:IssuesUrl 报告（附上截图），以便我们尽快修复。"
    )
    if ($ShotDir -and (Test-Path $ShotDir)) { $steps += "截图在：$ShotDir" } else { $ShotDir = $null }
    $text = $steps -join "`r`n"
    Write-Host ''
    foreach ($l in $steps) { Write-Host $l -ForegroundColor Yellow -BackgroundColor DarkRed }
    Write-Host ''
    try { [console]::Beep(880, 300); [console]::Beep(660, 300); [console]::Beep(880, 300) } catch { }
    if (-not [Environment]::UserInteractive -or $env:CI) { return }

    $title = [uri]::EscapeDataString("自动批准 $Name 失败")
    $body = [uri]::EscapeDataString(
        "install-macos-vm.ps1 经 VNC 自动批准 $Name 失败。`n`nmacOS：$MacVersion`nWindows：$([Environment]::OSVersion.VersionString)`n`n" +
        "（请把脚本留下的截图拖到这里；截图里如有个人信息请先遮掉）")
    $issue = "$script:IssuesUrl/new?title=$title&body=$body"

    $show = {
        param($text, $issue, $shotDir)
        Add-Type -AssemblyName System.Windows.Forms, System.Drawing
        Add-Type -Namespace VgpuAlert -Name Native -MemberDefinition @'
[StructLayout(LayoutKind.Sequential)] public struct FLASHWINFO { public uint cbSize; public IntPtr hwnd; public uint dwFlags; public uint uCount; public uint dwTimeout; }
[DllImport("user32.dll")] public static extern bool FlashWindowEx(ref FLASHWINFO pwfi);
[DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
'@ -ErrorAction SilentlyContinue
        # 不让 WinForms 按字体/DPI 事后缩放（那样居中算在缩放前，窗口会偏出屏幕），尺寸自己按 DPI 与文字量算
        $f = [Windows.Forms.Form]@{ Text = 'VMware-vGPU：需要你手动批准声卡驱动'; TopMost = $true; StartPosition = 'CenterScreen'
                                    AutoScaleMode = 'None'; FormBorderStyle = 'FixedDialog'; MaximizeBox = $false; MinimizeBox = $false }
        $k = $f.DeviceDpi / 96.0
        $font = [Drawing.Font]::new('Microsoft YaHei UI', 11)
        $wa = [Windows.Forms.Screen]::PrimaryScreen.WorkingArea
        $pad = [int](18 * $k)
        $textW = [math]::Min([int](720 * $k), $wa.Width - 2 * $pad - [int](40 * $k))
        $need = [Windows.Forms.TextRenderer]::MeasureText($text, $font, [Drawing.Size]::new($textW, 0), [Windows.Forms.TextFormatFlags]::WordBreak)
        $btnH = [int](34 * $k); $panelH = $btnH + [int](22 * $k)
        $f.ClientSize = [Drawing.Size]::new($textW + 2 * $pad, [math]::Min($need.Height + 2 * $pad + $panelH, $wa.Height - [int](60 * $k)))
        $lbl = [Windows.Forms.Label]@{ Text = $text; Dock = 'Fill'; Padding = [Windows.Forms.Padding]::new($pad); Font = $font }
        $panel = [Windows.Forms.FlowLayoutPanel]@{ Dock = 'Bottom'; Height = $panelH; FlowDirection = 'RightToLeft'; Padding = [Windows.Forms.Padding]::new([int](8 * $k)) }
        $ok = [Windows.Forms.Button]@{ Text = '知道了'; Width = [int](120 * $k); Height = $btnH }
        $gh = [Windows.Forms.Button]@{ Text = '去报告问题（GitHub）'; Width = [int](200 * $k); Height = $btnH }
        $ok.Add_Click({ $f.Close() })
        $gh.Add_Click({ Start-Process $issue })
        $panel.Controls.AddRange(@($ok, $gh))
        if ($shotDir -and (Test-Path $shotDir)) {
            $sh = [Windows.Forms.Button]@{ Text = '打开截图目录'; Width = [int](140 * $k); Height = $btnH }
            $sh.Add_Click({ Start-Process explorer.exe $shotDir })
            $panel.Controls.Add($sh)
        }
        $f.Controls.Add($lbl); $f.Controls.Add($panel)
        $colors = @([Drawing.Color]::FromArgb(255, 235, 59), [Drawing.Color]::FromArgb(255, 112, 67))
        $state = @{ n = 0 }
        $timer = [Windows.Forms.Timer]@{ Interval = 500 }
        $timer.Add_Tick({
            $state.n++
            $lbl.BackColor = $colors[$state.n % 2]
            # 头一分钟每 2 秒响一次
            if ($state.n % 4 -eq 0 -and $state.n -le 120) { [Media.SystemSounds]::Exclamation.Play() }
        })
        $f.Add_Shown({
            # 父进程以隐藏窗口启动本进程时，第一次显示窗口会被套用成隐藏；再显示一次
            [void][VgpuAlert.Native]::ShowWindow($f.Handle, 5)
            $fi = [VgpuAlert.Native+FLASHWINFO]::new()
            $fi.cbSize = [Runtime.InteropServices.Marshal]::SizeOf($fi); $fi.hwnd = $f.Handle
            $fi.dwFlags = 3 -bor 12; $fi.uCount = 0; $fi.dwTimeout = 0   # 标题与任务栏一起闪，直到窗口到前台
            [void][VgpuAlert.Native]::FlashWindowEx([ref]$fi)
            $f.Activate(); $timer.Start(); [Media.SystemSounds]::Exclamation.Play()
        })
        $f.Add_FormClosed({ $timer.Stop() })
        [void]$f.ShowDialog()
    }
    if ([Threading.Thread]::CurrentThread.GetApartmentState() -eq 'STA') {
        & $show $text $issue $ShotDir
    } else {
        $rs = [runspacefactory]::CreateRunspace(); $rs.ApartmentState = 'STA'; $rs.Open()
        $ps = [powershell]::Create(); $ps.Runspace = $rs
        try { [void]$ps.AddScript($show).AddArgument($text).AddArgument($issue).AddArgument($ShotDir).Invoke() } finally { $ps.Dispose(); $rs.Dispose() }
    }
}

Export-ModuleMember -Function Invoke-KextApproval, Show-KextApprovalAlert
