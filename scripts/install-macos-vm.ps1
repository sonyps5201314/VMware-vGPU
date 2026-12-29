# 无人值守安装 macOS 到一台新的 VMware 虚拟机。客体的进度都写 /dev/console（串口接到虚拟机目录的
# console.log），宿主据此跟踪；要按键时经 vmx 自带的 VNC（只监听本机）发。分几段：
#   1 安装   建虚拟机（scripts\new-vm.ps1），从 reims-util 的离线安装盘进恢复环境，打开终端运行 OPENCORE 卷上的
#            VMware-vGPU/recovery.sh：抹掉系统盘、运行安装盘上的 install-macos.sh。安装器自己重启几次装完，
#            停在设置助理。
#   2 放配置 安装器会把卷上原有的东西挪进 "Previous Content"、新建数据卷，所以首次开机配置只能装完再放：
#            等系统第一次开机（数据卷挂上）后关机，重做带启动选单的引导盘，选系统的恢复环境，在终端里运行
#            stage.sh，把 firstboot.sh、它的 LaunchDaemon 与账户信息放进数据卷，关机。
#   3 首次开机 用不带选单的引导盘开机，firstboot.sh 建管理员账户、跳过设置助理、打开远程登录，报告 IP 后关机。
#   4 收尾   卸下安装盘、VNC 与串口（-KeepSerial 留着串口与 serial=1）、用 identity.json 里的同一身份重做不带安装
#            配置的引导盘，开机；能 ssh 后按 -AutoLogin 写自动登录并重启，核对 GPU 与声卡。vmx 先备份成
#            .vmx.before-finish。声卡驱动 VoodooHDA 与我们的 kext 一样由 OpenCore 注入，不用批准。
#   VMware Tools 取自 VMware 安装目录里的 darwin.iso（unlocker 复制进去的，12.1.1），不随包分发：第 2 段把它与
#            /etc/pam.d/vmtoolsd（vmrun 的客体操作要用；SIP 开着时只有恢复环境里写得进）放进数据卷，首次开机装用户态部分
#            （剪贴板、拖放、分辨率、时间同步、关机重启、共享文件夹的挂载），收尾时取回共享文件夹驱动 vmhgfs.kext 放进
#            虚拟机目录的 vmware-tools\，与我们的 kext 一样由 OpenCore 注入（不用批准、SIP 不用关）。显卡驱动
#            VMwareGfx.kext 不装：它会接管我们借来显示画面的 SVGA。
#
# 用法：scripts\install-macos-vm.ps1 -Path <虚拟机目录> (-Installer <离线安装盘 .img> | -Version <版本> [-Package <pkg>])
#                                    [-UserName 账户名 [-FullName 全名] [-Password <SecureString>]]
#                                    [-Name 显示名] [-Language zh-Hans:252] [-Guest <客体包的 guest 目录>]
#                                    [-AutoLogin] [-NoGui] [-VncPort 5971] [-Resume] [-KeepSerial]
#        scripts\install-macos-vm.ps1 -Path <虚拟机目录> -Stage -UserName 账户名 [-FullName 全名] [-Password ...]
#        scripts\install-macos-vm.ps1 -Path <虚拟机目录> -Finish [-UserName 账户名 [-Password ...]] [-AutoLogin]
#        scripts\install-macos-vm.ps1 -Version <版本> -PrintUrls
#   -Version   没有 -Installer 时由 reims-util 做离线安装盘（放 -InstallerDir，默认 %LOCALAPPDATA%\VMware-vGPU\installers；
#              已有的盘逐块校验后复用，下了一半的接着下）：版本号（26.7.5，或 26 取最新的 26）、build（25G450）、
#              名字（tahoe）或 latest。InstallAssistant.pkg 多连接分段下载（-Connections，默认 8），每块按
#              Apple 的 chunklist 校验 SHA-256，坏块重下
#   -PrintUrls 只列出 InstallAssistant.pkg 与 chunklist 的直链，给迅雷、IDM 等下载工具用，什么也不做
#   -Package   用下载工具下好的 InstallAssistant.pkg：复制进安装盘时逐块按 chunklist 校验，任何一块不符即拒
#              （恢复镜像仍由 reims-util 下载，它小）
#   -UserName  不给就只做第 1 段，停在设置助理由人来点；给了没给 -Password 就当场问。
#              虚拟机目录里会生成 ssh\id_ed25519，首次开机把它的公钥加进该账户，宿主可免密 ssh 登录
#   -Resume    虚拟机已建好（同一目录），从第 1 段的开机进恢复环境做起
#   -Stage     系统已装好（停在设置助理或已开过机），从第 2 段做起；虚拟机开着就直接断电
#   -Finish    只做收尾（虚拟机已关机，或正在关机）；给了 -UserName 也问密码（写自动登录、关机都要 sudo）
#   -AutoLogin 装好后开机自动登录该账户（收尾时经 ssh 写 /etc/kcpassword）
#   -PasswordStdin 密码从标准输入的第一行读（新建虚拟机向导这样传，密码不上命令行）
# 环境变量 VGPU_PROGRESS=1 时（向导）另打 "##vgpu stage <段>"、"##vgpu percent <百分比> <说明>" 的标记行，
# 段依次是 download、create、install、stage、firstboot、finish、done；失败时先打 "##vgpu error <原因>"。
# 账户名、全名、密码只能用 ASCII（经 VNC 按美式键盘输入）。密码经 VNC 输入到客体、经 ssh 的标准输入给 sudo，
# 首次开机用完即删（-AutoLogin 时以 /etc/kcpassword 的形式留在客体里，这是 macOS 自动登录本来的做法）。
#Requires -Version 5.1
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Path,
    [string]$Installer,
    [string]$Version,
    [string]$Package,
    [switch]$PrintUrls,
    [string]$InstallerDir = (Join-Path $env:LOCALAPPDATA 'VMware-vGPU\installers'),
    [ValidateRange(1, 16)] [int]$Connections = 8,
    [string]$UserName,
    [string]$FullName,
    [securestring]$Password,
    [switch]$PasswordStdin,
    [string]$Name,
    [string]$Language,
    [string]$Guest,
    [int]$VncPort = 5971,
    [switch]$NoGui,
    [switch]$Resume,
    [switch]$Stage,
    [switch]$Finish,
    [switch]$KeepSerial,
    [switch]$AutoLogin,
    [int]$MemoryMB = 8192,
    [int]$Cores = 8,
    [int]$DiskGB = 128
)
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot 'common.psm1') -Force
Initialize-Script
# 向导从这一行取失败的原因；错误照常抛出（退出码 1）。
trap { if ($env:VGPU_PROGRESS -eq '1') { Write-Host "##vgpu error $($_.Exception.Message -replace '\s*[\r\n]+\s*', ' ')" }; break }
Import-Module (Join-Path $PSScriptRoot 'vnc.psm1') -Force
Import-Module (Join-Path $PSScriptRoot 'reims-util.psm1') -Force
$root = Split-Path -Parent $PSScriptRoot

if ($PrintUrls) {
    if (-not $Version) { throw '-PrintUrls 要和 -Version 一起给' }
    Invoke-Native (Get-ReimsUtil) @('offline-installer', $Version, '--print-urls') -OnLine { param($l) Write-Host $l }
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    Write-Host "`n用本脚本安装时：scripts\install-macos-vm.ps1 -Path <虚拟机目录> -Version $Version -Package <下好的 InstallAssistant.pkg> ..."
    exit 0
}
if (-not $Path) { throw '要给 -Path（虚拟机目录）' }
if (@($Resume, $Stage, $Finish | Where-Object { $_ }).Count -gt 1) { throw '-Resume、-Stage、-Finish 只给一个' }
if ($Stage -and -not $UserName) { throw '-Stage 要给 -UserName（要建的账户）' }

$vmware = (Get-ItemProperty 'HKLM:\SOFTWARE\VMware, Inc.\VMware Workstation' -ErrorAction SilentlyContinue).InstallPath
if (-not $vmware) { $vmware = 'C:\Program Files\VMware\VMware Workstation\' }
$vmrun = Join-Path $vmware 'vmrun.exe'
$toolsIso = Join-Path $vmware 'darwin.iso'
if (-not $Language) {
    $Language = if ((Get-Culture).Name -like 'zh-*') { 'zh-Hans:252' } else { 'en-US:0' }
}
# 客体包：发布包里解压在 guest\，源码树里是 out\guest\（与 new-vm.ps1、make-opencore.ps1 相同）。
if (-not $Guest) {
    $Guest = if (Test-Path (Join-Path $root 'guest\ReimsVmwarePci.kext')) { Join-Path $root 'guest' } else { Join-Path $root 'out\guest' }
}

$plain = $null
if ($UserName) {
    if ($UserName -cnotmatch '^[a-z_][a-z0-9_.-]{0,31}$') { throw "账户名只能是小写字母、数字、_ . -，以字母或 _ 开头：$UserName" }
    if (-not $FullName) { $FullName = $UserName }
    if ($PasswordStdin) {
        $line = [Console]::In.ReadLine()
        if (-not $line) { throw '-PasswordStdin：标准输入里没有密码' }
        $Password = ConvertTo-SecureString -String $line -AsPlainText -Force
        $line = $null
    }
    if (-not $Password) { $Password = Read-Host -AsSecureString "客体账户 $UserName 的密码" }
    $plain = [Net.NetworkCredential]::new('', $Password).Password
    foreach ($v in $FullName, $plain) {
        if ($v -notmatch '^[\x20-\x7e]+$') { throw '全名与密码只能用可打印的 ASCII 字符（经 VNC 输入）' }
    }
}

if ($Resume -or $Stage -or $Finish) {
    $vmx = (Get-ChildItem -Path $Path -Filter *.vmx | Select-Object -First 1).FullName
    if (-not $vmx) { throw "$Path 里没有 vmx" }
} else {
    if (-not $Installer) {
        if (-not $Version) { throw '要给 -Installer（已有的离线安装盘 .img）或 -Version（如 26.7.5、tahoe）' }
        New-Item -ItemType Directory -Force $InstallerDir | Out-Null
        $ruArgs = @('--json', '--connections', "$Connections", 'offline-installer', $Version, '-o', $InstallerDir)
        if ($Package) { $ruArgs += @('--package', (Resolve-Path $Package).Path) }
        Write-Stage download "做 macOS $Version 的离线安装盘（$InstallerDir）……"
        # --json：进度是 JSON 行（step、note、progress），最后一行是结果（做好的盘）或错误。
        $ru = @{ result = $null; failure = $null; step = ''; shown = [DateTime]::MinValue }
        Invoke-Native (Get-ReimsUtil) $ruArgs -OnLine {
            param($line)
            $e = $line | ConvertFrom-Json
            switch ($e.event) {
                'step' { $ru.step = $e.message; Write-Host $e.message }
                'note' { Write-Host $e.message }
                'progress' {
                    $now = [DateTime]::UtcNow
                    if ($e.total) {
                        $pct = 100.0 * $e.done / $e.total
                        Write-Percent $pct $ru.step
                        # 控制台上每 10 秒报一次
                        if (($now - $ru.shown).TotalSeconds -ge 10 -or $e.done -eq $e.total) {
                            Write-Host ('  {0:0.0}%（{1:0.0} / {2:0.0} GiB）' -f $pct, ($e.done / 1GB), ($e.total / 1GB))
                            $ru.shown = $now
                        }
                    }
                }
                'done' { $ru.result = $e.result }
                'error' { $ru.failure = $e.message }
            }
        }
        if ($LASTEXITCODE -or -not $ru.result) { throw "reims-util offline-installer 失败（$LASTEXITCODE）：$($ru.failure)" }
        $Installer = $ru.result.image
        if (-not $Installer -or -not (Test-Path $Installer)) { throw "reims-util 没有报告做好的安装盘：$($ru.result | ConvertTo-Json -Compress)" }
    } elseif ($Version -or $Package) {
        throw '-Installer 与 -Version/-Package 只给一种'
    }
    $nv = @{ Path = $Path; Installer = $Installer; Language = $Language; SerialLog = $true; VncPort = $VncPort
             MemoryMB = $MemoryMB; Cores = $Cores; DiskGB = $DiskGB; Guest = $Guest }
    if ($Name) { $nv.Name = $Name }
    Write-Stage create '建虚拟机……'
    $vmx = & (Join-Path $PSScriptRoot 'new-vm.ps1') @nv | Select-Object -Last 1
}
$dir = Split-Path -Parent $vmx
$console = Join-Path $dir 'console.log'
$vmwareLog = Join-Path $dir 'vmware.log'
$identity = Join-Path $dir 'identity.json'
$toolsDir = Join-Path $dir 'vmware-tools'
$hgfsKext = Join-Path $toolsDir 'vmhgfs.kext'

function Get-Tail([string]$file, [long]$from) {
    if (-not (Test-Path $file)) { return '' }
    $fs = [IO.File]::Open($file, 'Open', 'Read', 'ReadWrite')
    try {
        if ($fs.Length -le $from) { return '' }
        $fs.Position = $from
        $buf = [byte[]]::new($fs.Length - $from)
        $n = $fs.Read($buf, 0, $buf.Length)
        [Text.Encoding]::UTF8.GetString($buf, 0, $n)
    } finally { $fs.Dispose() }
}
function Get-Size([string]$file) { if (Test-Path $file) { (Get-Item $file).Length } else { 0 } }
# vmware.log 每次开机换新文件（旧的改名成 vmware-0.log），客体重启时不换；用开头一行认是哪一次开机的。
function Get-LogId {
    if (-not (Test-Path $vmwareLog)) { return '' }
    $r = [IO.StreamReader]::new([IO.File]::Open($vmwareLog, 'Open', 'Read', 'ReadWrite'))
    try { $r.ReadLine() } finally { $r.Dispose() }
}

function Save-Shot([string]$tag) {
    try {
        $v = Connect-Vnc -Port $VncPort -TimeoutSeconds 5
        $p = Join-Path $dir "install-$tag-$(Get-Date -Format 'HHmmss').bmp"
        Save-VncScreen $v $p; Close-Vnc $v
        Write-Host "截图：$p"
    } catch { Write-Warning "截图失败：$($_.Exception.Message)" }
}

function Test-Running { @(Invoke-Native $vmrun @('list') -StdErr Hide | Select-Object -Skip 1) -contains $vmx }

function Start-Vm([switch]$Gui) {
    Invoke-Native $vmrun @('-T', 'ws', 'start', $vmx, $(if ($NoGui -and -not $Gui) { 'nogui' } else { 'gui' })) -Check |
        ForEach-Object { Write-Host $_ }
}

# 断电：客体没有 VMware Tools，软关机不了；只在系统空闲（设置助理、启动选单）时用。
function Stop-Vm {
    if (-not (Test-Running)) { return }
    Invoke-Native $vmrun @('-T', 'ws', 'stop', $vmx, 'hard') -Check | ForEach-Object { Write-Host $_ }
    Wait-PowerOff 60
}

function Wait-PowerOff([int]$seconds) {
    $deadline = [DateTime]::UtcNow.AddSeconds($seconds)
    while (Test-Running) {
        if ([DateTime]::UtcNow -gt $deadline) { throw "等了 $seconds 秒虚拟机还没关机" }
        Start-Sleep -Seconds 2
    }
}

# 等串口日志（自 $from 起）匹配 $pattern 之一，返回匹配；客体写了 VGPU-* FAIL、panic、虚拟机关了或超时就抛错
# （并留一张截图）。panic 看本次开机的整个 vmware.log。
function Wait-Console([long]$from, [string[]]$pattern, [int]$seconds, [string]$what) {
    $deadline = [DateTime]::UtcNow.AddSeconds($seconds)
    $check = [DateTime]::UtcNow.AddSeconds(10)
    while ($true) {
        $t = Get-Tail $console $from
        foreach ($p in $pattern) {
            $m = [regex]::Match($t, $p)
            if ($m.Success) { return $m }
        }
        if ($t -match 'VGPU-(AUTO|SETUP) FAIL[^\r\n]*') { Save-Shot 'fail'; throw $Matches[0] }
        if ((Get-Tail $vmwareLog 0) -match 'DarwinPanic: ([^\r\n]*)') { Save-Shot 'panic'; throw "客体 panic：$($Matches[1])" }
        if ([DateTime]::UtcNow -gt $deadline) { Save-Shot 'timeout'; throw "等了 $seconds 秒还没有$what" }
        if ([DateTime]::UtcNow -gt $check) {
            if (-not (Test-Running)) { throw "虚拟机关机了，没等到$what（见 $console）" }
            $check = [DateTime]::UtcNow.AddSeconds(10)
        }
        Start-Sleep -Seconds 2
    }
}

# sh 的单引号字面量
function ConvertTo-ShQuoted([string]$s) { "'" + $s.Replace("'", "'\''") + "'" }

# 重做引导盘（身份取自 identity.json，不变）。-Payload 带上 guest\vmware-setup；
# -Picker 显示启动选单并一直等；-Serial 内核日志走串口。
function New-Boot([switch]$Picker, [switch]$Payload, [switch]$Serial) {
    if (-not (Test-Path $identity)) { throw "$identity 不在：引导盘不是 new-vm.ps1 做的，重做会换掉虚拟机的身份" }
    $oc = @{ Output = (Join-Path $dir 'OpenCore.vmdk'); IdentityFile = $identity; Guest = $Guest; Language = $Language }
    if ($Payload) {
        $oc.AddDir = @("$(Join-Path $root 'guest\vmware-setup'),VMware-vGPU")
        # VMware Tools 的安装盘：stage.sh 把它拷进数据卷，首次开机装
        if (Test-Path -LiteralPath $toolsIso) {
            $iso = Join-Path $toolsDir 'iso'
            New-Item -ItemType Directory -Force $iso | Out-Null
            Copy-Item -LiteralPath $toolsIso -Destination $iso -Force
            $oc.AddDir += "$iso,VMware-Tools"
        } else {
            Write-Warning "没有 $toolsIso（unlocker 会把它放进 VMware 的安装目录）：不装 VMware Tools"
        }
    }
    # 共享文件夹驱动（收尾时从客体取回）：与我们的 kext 一样由 OpenCore 注入
    if (Test-Path -LiteralPath (Join-Path $hgfsKext 'Contents\Info.plist')) { $oc.ExtraKext = @($hgfsKext) }
    if ($Picker) { $oc.ShowPicker = $true; $oc.Timeout = 0 }
    if ($Serial) { $oc.SerialLog = $true }
    & (Join-Path $PSScriptRoot 'make-opencore.ps1') @oc | Out-Null
    if ($Payload) { Remove-Item -Recurse -Force (Join-Path $toolsDir 'iso') -ErrorAction SilentlyContinue }
}

# 恢复环境里打开终端（"实用工具 > 终端"是 ⇧⌘T），回一个标记确认它在接收输入；不成就关掉菜单再试。
# 返回连着的 VNC。
function Open-RecoveryTerminal {
    $v = Connect-Vnc -Port $VncPort
    for ($try = 1; $try -le 5; $try++) {
        $mark = "VGPU-TERM-$try-$(Get-Random)"
        $at = Get-Size $console
        Send-VncChord $v 'Escape'
        Send-VncChord $v 'shift+cmd+t'
        Start-Sleep -Seconds 4
        Send-VncText $v "echo $mark > /dev/console`n"
        $deadline = [DateTime]::UtcNow.AddSeconds(15)
        while ([DateTime]::UtcNow -lt $deadline) {
            if ((Get-Tail $console $at).Contains($mark)) { return $v }
            Start-Sleep -Milliseconds 500
        }
        Write-Host "终端第 $try 次没有回应，重试"
        Start-Sleep -Seconds 10
    }
    Close-Vnc $v
    Save-Shot 'terminal'
    throw '恢复环境里打不开终端'
}

# 恢复环境的界面进程起来后 launchd 会在控制台报它们的查找失败；见到其中一个就说明界面已在。
$recoveryUp = 'requestor = (RecoveryOS Agen|Recovery Spring|Language Choose)'
# 正常开机（不是安装器、不是恢复环境）时 APFS 挂上数据卷（role 40）。
$systemUp = 'found volume \S+ with role = 40 in APFS container'
# 挂上 OPENCORE 卷（外置盘上名为 OPENCORE 的 EFI 分区）
$mountOc = 'diskutil mount $(diskutil list external physical | awk ''$2 == "EFI" && $3 == "OPENCORE" { print $NF }'') > /dev/null && '

# 第 1 段：从安装盘进恢复环境，抹盘、运行 install-macos.sh；返回安装器接手时的串口日志位置。
function Install-System {
    Write-Stage install '开机，从安装盘进恢复环境安装 macOS（约半小时到一小时）'
    $from = Get-Size $console
    Start-Vm
    Write-Host '已开机，等恢复环境……'
    $null = Wait-Console $from $recoveryUp 600 '进入恢复环境'
    Start-Sleep -Seconds 8
    $v = Open-RecoveryTerminal
    try {
        Write-Host '终端已就绪，运行 recovery.sh（抹盘、安装）'
        $at = Get-Size $console
        Send-VncText $v ($mountOc + "sh /Volumes/OPENCORE/VMware-vGPU/recovery.sh; printf '\033c'`n")
    } finally { Close-Vnc $v }
    $m = Wait-Console $at 'VGPU-AUTO erase (\S+)' 60 '开始抹盘'
    Write-Host "抹盘：$($m.Groups[1].Value)"
    # install-macos.sh 以 startosinstall 结束：它准备好安装后多半先退出（退出码 0），十几秒后系统重启进安装器；
    # 也有它打出 Restarting... 后系统当即关机、recovery.sh 来不及报退出码的时候，这时控制台上有关机的
    # “System going down for install”，同样是准备好了。
    $m = Wait-Console $at 'VGPU-AUTO install-macos.sh exit (\d+)', 'System going down for install' 3600 '运行完 install-macos.sh'
    if ($m.Groups[1].Success -and $m.Groups[1].Value -ne '0') { Save-Shot 'install'; throw "install-macos.sh 失败（退出码 $($m.Groups[1].Value)），见 $console" }
    Write-Host '安装器已准备好，虚拟机将重启进安装器（之后还会自己重启几次）'
    Get-Size $console
}

# 第 2 段：从启动选单进系统的恢复环境，运行 stage.sh 后关机。
function Set-FirstBoot {
    Write-Stage stage '重做带启动选单的引导盘（带首次开机配置）'
    New-Boot -Picker -Payload -Serial
    for ($try = 1; ; $try++) {
        $from = Get-Size $console
        $logId = Get-LogId
        Start-Vm
        # 固件转交 OpenCore 后几秒出选单；选单一直等，按晚了不要紧，按早了收不到。
        $deadline = [DateTime]::UtcNow.AddSeconds(90)
        while ([DateTime]::UtcNow -lt $deadline) {
            if ((Get-LogId) -ne $logId -and (Get-Tail $vmwareLog 0) -match 'About to do EFI boot') { break }
            Start-Sleep -Seconds 1
        }
        Start-Sleep -Seconds 10
        # 选单的顺序：系统、系统的恢复环境、安装盘的恢复环境、重置 NVRAM。固件轮询键盘，键要按住约 300 ms。
        $v = Connect-Vnc -Port $VncPort
        try {
            Send-VncChord $v 'Right' -HoldMs 300
            Start-Sleep -Milliseconds 500
            Send-VncChord $v 'Return' -HoldMs 300
        } finally { Close-Vnc $v }
        Write-Host "已在启动选单选恢复环境（第 $try 次），等它起来……"
        $m = Wait-Console $from $recoveryUp, $systemUp 600 '进入恢复环境'
        if ($m.Value -match 'requestor') { break }
        if ($try -ge 3) { throw '三次都没从启动选单进到恢复环境' }
        Write-Host '进的是系统，断电重来'
        Stop-Vm
    }
    Start-Sleep -Seconds 8
    $v = Open-RecoveryTerminal
    try {
        Write-Host '终端已就绪，运行 stage.sh（放首次开机配置）'
        $at = Get-Size $console
        $envs = "NAME=$(ConvertTo-ShQuoted $UserName) FULLNAME=$(ConvertTo-ShQuoted $FullName) PASSWORD=$(ConvertTo-ShQuoted $plain) " +
                "SSHKEY=$(ConvertTo-ShQuoted $sshPub) "
        Send-VncText $v ($mountOc + $envs + "sh /Volumes/OPENCORE/VMware-vGPU/stage.sh && shutdown -h now`n")
    } finally { Close-Vnc $v }
    $null = Wait-Console $at 'VGPU-AUTO staged' 120 '放好首次开机配置'
    Write-Host '首次开机配置已放进数据卷，恢复环境关机'
    Wait-PowerOff 300
}

# 第 3 段：开机让 firstboot.sh 做完；返回客体报告的 IP。
function Invoke-FirstBoot {
    Write-Stage firstboot '重做引导盘（不带选单），开机做首次开机配置'
    New-Boot -Serial
    $from = Get-Size $console
    Start-Vm
    $null = Wait-Console $from 'VGPU-SETUP done' 1800 '完成首次开机配置'
    $t = Get-Tail $console $from
    foreach ($l in [regex]::Matches($t, 'VGPU-SETUP ([^\r\n]*)')) { Write-Host "  客体：$($l.Groups[1].Value)" }
    $ip = [regex]::Match($t, 'VGPU-SETUP ip (\d+\.\d+\.\d+\.\d+)').Groups[1].Value
    Write-Host "首次开机配置完成（账户 $UserName$(if ($ip) { "，IP $ip" })），客体关机后收尾"
    $ip
}

# vmx 里去掉匹配 $drop 的行、加上 $add 的行（虚拟机关着时）。
function Edit-Vmx([string]$drop, [string[]]$add = @()) {
    $lines = @([IO.File]::ReadAllLines($vmx) | Where-Object { $_ -notmatch $drop }) + $add
    [IO.File]::WriteAllText($vmx, (($lines -join "`r`n") + "`r`n"))
}

# 登录这台虚拟机的 ssh 配置：用它自己的密钥，主机密钥记在它自己的 known_hosts 里，不碰用户的。
# 路径用正斜杠并加引号（ssh_config 里反斜杠是转义符，空格分隔多个文件）。
function Set-SshConfig([string]$ip) {
    $fw = { param($p) '"' + $p.Replace('\', '/') + '"' }
    Set-Content -Encoding ascii -Path $cfg -Value @(
        'Host vm',
        "    HostName $ip",
        "    User $UserName",
        "    IdentityFile $(& $fw $key)",
        '    IdentitiesOnly yes',
        "    UserKnownHostsFile $(& $fw (Join-Path $keyDir 'known_hosts'))",
        '    StrictHostKeyChecking accept-new',
        '    ConnectTimeout 5',
        '    ServerAliveInterval 5',
        '    ServerAliveCountMax 3')
}

# 在客体里运行命令，返回输出的各行（退出码在 $LASTEXITCODE）。-Sudo：命令里的 sudo -S 从标准输入读密码。
# -Data：跟在密码那一行后面的标准输入（sudo 读密码只读到换行，其余留给命令）。
function Invoke-Guest([string]$command, [switch]$Sudo, [string]$Data) {
    $io = @{ StdErr = 'Hide' }
    if ($Sudo) { $io.InputText = (@($plain) + @($Data | Where-Object { $_ }) | ForEach-Object { "$_`n" }) -join '' }
    Invoke-Native ssh @('-F', $cfg, '-o', 'BatchMode=yes', 'vm', $command) @io
}

# /etc/kcpassword：密码加一个 NUL、补 NUL 到 12 的倍数，与苹果固定的 11 字节循环异或（macOS 自动登录的格式；
# Tahoe 上 sysadminctl -autologin set 报 SACSetAutoLoginPassword error:22，只能自己写）。返回 base64。
function ConvertTo-KcPassword([string]$p) {
    $key = 0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F
    $b = [Text.Encoding]::UTF8.GetBytes($p)
    $out = [byte[]]::new([math]::Ceiling(($b.Length + 1) / 12) * 12)
    for ($i = 0; $i -lt $out.Length; $i++) { $out[$i] = $(if ($i -lt $b.Length) { $b[$i] } else { 0 }) -bxor $key[$i % 11] }
    [Convert]::ToBase64String($out)
}

$loginPrefs = '/Library/Preferences/com.apple.loginwindow'

# 让 $UserName 开机自动登录：写 /etc/kcpassword 与 autoLoginUser，写完读回比对，成了返回 $true。
# 设置助理在首次开机配置那次开机给自己（_mbsetupuser）设过一次性的自动登录，标记 oneTimeAutoLogin 往往还留着，也要
# 删掉：留着的话，自动登录一次后 loginwindow 就把这两样都清掉。
function Set-AutoLogin {
    $kc = ConvertTo-KcPassword $plain
    $out = Invoke-Guest -Sudo -Data $kc ("sudo -S -p '' sh -c 'umask 077; /usr/bin/base64 -D > /etc/kcpassword && chown root:wheel /etc/kcpassword && " +
        "defaults write $loginPrefs autoLoginUser -string $UserName && { defaults delete $loginPrefs oneTimeAutoLogin 2>/dev/null; /usr/bin/base64 < /etc/kcpassword; }'")
    "$out".Trim() -eq $kc
}

# 自动登录的设置在不在（登录过一次之后还在，以后开机才都会登录）。
function Test-AutoLogin {
    "$(Invoke-Guest "test -e /etc/kcpassword && defaults read $loginPrefs autoLoginUser")".Trim() -eq $UserName
}

# 宿主时区的 IANA 名（如 Asia/Shanghai），问不出来返回空串。PowerShell 7 用不了 WinRT 投影，5.1 的 .NET 又没有
# 名称换算，各用自己有的那个。
function Get-HostTimeZone {
    try {
        if ($PSVersionTable.PSVersion.Major -ge 6) {
            $iana = ''
            $region = [Globalization.RegionInfo]::CurrentRegion.TwoLetterISORegionName
            if ([TimeZoneInfo]::TryConvertWindowsIdToIanaId([TimeZoneInfo]::Local.Id, $region, [ref]$iana)) { return $iana }
        } else {
            $null = [Windows.Globalization.Calendar, Windows.Globalization, ContentType = WindowsRuntime]
            return [Windows.Globalization.Calendar]::new().GetTimeZone()
        }
    } catch { Write-Verbose "问不出宿主的时区：$_" }
    ''
}

# 新装的 macOS 是美国太平洋时间（设置助理里选时区那一步跳过了）：改成宿主的时区，读回比对，成了返回时区名。
# systemsetup 成了也可能打印 Error:-99，所以只看 /etc/localtime 指向哪里（它过一两秒才改）。它的名单比 Windows 能给的
# 少十来个（Etc/UTC、America/Buenos_Aires 等），时区文件却都有：这些直接改链接。
function Set-GuestTimeZone {
    $zone = Get-HostTimeZone
    if ($zone -notmatch '^[A-Za-z0-9_+\-]+(/[A-Za-z0-9_+\-]+)*$') { return '' }
    $out = Invoke-Guest -Sudo ("sudo -S -p '' sh -c 'f=/var/db/timezone/zoneinfo/$zone; at() { test `$(readlink /etc/localtime) = `$f; }; " +
        "systemsetup -settimezone $zone >/dev/null 2>&1; for i in 1 2 3 4 5; do at && break; sleep 1; done; " +
        "at || { test -f `$f && ln -sf `$f /etc/localtime; }; readlink /etc/localtime'")
    if ("$out".Trim() -match "/zoneinfo/$([regex]::Escape($zone))$") { return $zone }
    ''
}

# 等到能 ssh 登录，返回 macOS 版本。
function Wait-Ssh([int]$seconds) {
    $deadline = [DateTime]::UtcNow.AddSeconds($seconds)
    while ($true) {
        $out = Invoke-Guest 'sw_vers -productVersion'
        if ($LASTEXITCODE -eq 0 -and $out) { return "$out".Trim() }
        if ([DateTime]::UtcNow -gt $deadline) { throw "等了 $seconds 秒还是 ssh 不上 $UserName@$ip" }
        Start-Sleep -Seconds 5
    }
}

# 让客体自己关机。关机卡住时 launchd 的诊断偶尔把内核弄 panic（evidence/2026-12-26/opencore-e1000e），
# panic 或超时就断电，此时系统已在关机、数据都已落盘。
function Stop-Guest([int]$seconds) {
    $from = Get-Size $vmwareLog
    $null = Invoke-Guest -Sudo "sudo -S -p '' shutdown -h now"
    $deadline = [DateTime]::UtcNow.AddSeconds($seconds)
    while (Test-Running) {
        if ((Get-Tail $vmwareLog $from) -match 'DarwinPanic: ([^\r\n]*)') { Write-Warning "客体关机时 panic（$($Matches[1])），断电"; break }
        if ([DateTime]::UtcNow -gt $deadline) { Write-Warning "等了 $seconds 秒客体还没关机，断电"; break }
        Start-Sleep -Seconds 2
    }
    Stop-Vm
}

# 不带安装配置的引导盘，记下做盘的包版本与参数：发布包更新后，启动器据此在开机前按新包重做
# （scripts\refresh-bootdisk.ps1）。
function Update-FinalBoot {
    New-Boot -Serial:$KeepSerial
    $versionFile = Join-Path $root 'VERSION'
    $built = if (Test-Path $versionFile) { (Get-Content -Raw $versionFile).Trim() } else { 'dev' }
    Write-Utf8File (Join-Path $dir 'OpenCore.stamp') ((@("version=$built", "language=$Language",
        "serial=$(if ($KeepSerial) { 1 } else { 0 })") -join "`r`n") + "`r`n")
}

# 首次开机把 VMware Tools 的共享文件夹驱动留在 /var/vmware-vgpu/vmhgfs.kext：取回虚拟机目录，删掉客体上那份。
# 取到了返回 $true（要重做引导盘、重启才载入）。
function Get-HgfsKext {
    if (Test-Path -LiteralPath (Join-Path $hgfsKext 'Contents\Info.plist')) { return $false }
    $null = Invoke-Guest 'test -f /var/vmware-vgpu/vmhgfs.kext/Contents/Info.plist'
    if ($LASTEXITCODE) { return $false }
    New-Item -ItemType Directory -Force $toolsDir | Out-Null
    $null = Invoke-Native scp @('-F', $cfg, '-q', '-r', 'vm:/var/vmware-vgpu/vmhgfs.kext', $toolsDir) -StdErr Hide
    if ($LASTEXITCODE -or -not (Test-Path -LiteralPath (Join-Path $hgfsKext 'Contents\Info.plist'))) {
        Write-Warning '取不回共享文件夹驱动 vmhgfs.kext：VMware 的共享文件夹用不了'
        Remove-Item -Recurse -Force $hgfsKext -ErrorAction SilentlyContinue
        return $false
    }
    $null = Invoke-Guest -Sudo "sudo -S -p '' rm -rf /var/vmware-vgpu"
    Write-Host '已取回 VMware Tools 的共享文件夹驱动，重做引导盘时由 OpenCore 注入'
    $true
}

# 第 4 段：等客体关机 → 卸下安装盘、VNC 与串口，重做引导盘 → 开机；给了 -UserName 且知道 IP 时 ssh 登录，
# 把时区设成宿主的，按 -AutoLogin 写自动登录后重启，核对 GPU 与声卡。
function Complete-Vm([string]$ip) {
    Write-Stage finish '收尾：卸下安装盘、重做引导盘、开机'
    Wait-PowerOff 600
    $drop = if ($KeepSerial) { '^\s*(usb_xhci:1|RemoteDisplay\.vnc)\.' } else { '^\s*(usb_xhci:1|serial0|RemoteDisplay\.vnc)\.' }
    $login = $UserName -and $ip
    Copy-Item -LiteralPath $vmx "$vmx.before-finish" -Force
    Edit-Vmx $drop
    Write-Host "已卸下安装盘、关掉 VNC$(if (-not $KeepSerial) { ' 与串口' })（原 vmx 备份为 $vmx.before-finish）"

    if (Test-Path $identity) {
        Update-FinalBoot
        Write-Host '已重做引导盘（不带安装配置）'
    } else {
        Write-Warning "$dir 里没有 identity.json（引导盘不是 new-vm.ps1 做的），引导盘不动"
    }

    Start-Vm
    if (-not $login) { Write-Stage done '已开机'; return }
    Set-SshConfig $ip
    Write-Host "已开机，等 $ip 上的 ssh……"
    $mac = Wait-Ssh 600
    $hgfs = Get-HgfsKext

    $zone = Set-GuestTimeZone
    if ($zone) { Write-Host "客体时区已设成宿主的（$zone）" }
    else { Write-Warning '没能把客体时区设成宿主的，可在"系统设置 > 通用 > 日期与时间"里自己选' }

    if ($AutoLogin) {
        # 首次开机时写不成（设置助理的一次性自动登录事后会清掉），在这里写
        if (Set-AutoLogin) { Write-Host "已开自动登录（$UserName）" }
        else { Write-Warning '写自动登录没成，装完后可在"系统设置 > 用户与群组"里自己打开' }
    }
    # 自动登录下次开机才生效、共享文件夹驱动要重做引导盘：关机再开机
    if ($AutoLogin -or $hgfs) {
        Write-Host "客体关机后再开机$(if ($AutoLogin) { '，自动登录' })$(if ($hgfs) { '（引导盘加上共享文件夹驱动）' })"
        Stop-Guest 300
        if ($hgfs) { Update-FinalBoot }
        Start-Vm
        $null = Wait-Ssh 600
    }

    # 核对：开机后 WindowServer 起来前 system_profiler 报不出 Metal，等一会儿
    $deadline = [DateTime]::UtcNow.AddSeconds(180)
    while ($true) {
        $gpu = @(Invoke-Guest 'system_profiler SPDisplaysDataType 2>/dev/null | grep -E "Chipset Model|Metal"' | ForEach-Object { $_.Trim() })
        if (($gpu -match 'Metal') -or [DateTime]::UtcNow -gt $deadline) { break }
        Start-Sleep -Seconds 10
    }
    $loaded = @(Invoke-Guest 'kextstat 2>/dev/null | grep -c org.voodoo.driver.VoodooHDA') -match '^[1-9]'
    Write-Host "macOS $mac：$(if ($gpu) { $gpu -join '；' } else { '（没报出显卡）' })；VoodooHDA $(if ($loaded) { '已加载' } else { '未加载（没有声音设备）' })"
    if (Test-Path -LiteralPath $toolsIso) {
        $tools = ''
        # 第一次自动登录后客体忙着建索引（负载 30 多），vmtoolsd 要一两分钟以上才连上 VMware。
        $deadline = [DateTime]::UtcNow.AddSeconds(300)
        do {
            $tools = "$(Invoke-Native $vmrun @('-T', 'ws', 'checkToolsState', $vmx) -StdErr Hide)".Trim()
            if ($tools -eq 'running') { break }
            Start-Sleep -Seconds 5
        } while ([DateTime]::UtcNow -lt $deadline)
        $hgfsUp = @(Invoke-Guest 'kmutil showloaded --list-only 2>/dev/null | grep -c com.vmware.kext.vmhgfs') -match '^[1-9]'
        Write-Host "VMware Tools：$(if ($tools -eq 'running') { '在运行' } else { "没在运行（$tools）" })；共享文件夹驱动$(if ($hgfsUp) { '已加载' } else { '未加载' })"
    }
    if ($AutoLogin) {
        $deadline = [DateTime]::UtcNow.AddSeconds(90)
        do {
            $who = "$(Invoke-Guest 'stat -f %Su /dev/console')".Trim()
            if ($who -eq $UserName) { break }
            Start-Sleep -Seconds 5
        } while ([DateTime]::UtcNow -lt $deadline)
        Write-Host $(if ($who -eq $UserName) { "已自动登录到 $UserName 的桌面" } else { "开机后没有自动登录（控制台用户 $who）" })
        if (-not (Test-AutoLogin)) {
            if (Set-AutoLogin) { Write-Host '自动登录的设置被 macOS 清掉了，已重写，下次开机起生效' }
            else { Write-Warning '自动登录的设置被 macOS 清掉了，重写没成：可在"系统设置 > 用户与群组"里自己打开' }
        }
    }
    Write-Stage done "安装完成。宿主登录：ssh -F `"$cfg`" vm"
}

# 宿主登录用的密钥：只给这台虚拟机用，放在它的目录里。
$sshPub = ''
if ($UserName) {
    $keyDir = Join-Path $dir 'ssh'
    $key = Join-Path $keyDir 'id_ed25519'
    $cfg = Join-Path $keyDir 'config'
    if ($Finish -and -not (Test-Path $key)) { throw "$key 不在：这台虚拟机不是本脚本装的，-Finish 时别给 -UserName" }
    if (-not (Test-Path $key)) {
        New-Item -ItemType Directory -Force $keyDir | Out-Null
        $null = Invoke-Native ssh-keygen @('-q', '-t', 'ed25519', '-N', '', '-C', "vmware-vgpu@$((Split-Path -Leaf $dir) -replace '[^\w.-]', '_')", '-f', $key) -Check
    }
    $sshPub = (Get-Content -Raw "$key.pub").Trim()
}

if ($Finish) {
    $ip = [regex]::Matches((Get-Tail $console 0), 'VGPU-SETUP ip (\d+\.\d+\.\d+\.\d+)') |
        Select-Object -Last 1 | ForEach-Object { $_.Groups[1].Value }
    Complete-Vm $ip
    exit 0
}

if ($Stage) {
    if (Test-Running) { Write-Host '虚拟机开着，断电'; Stop-Vm }
} else {
    $at = Install-System
    if (-not $UserName) {
        Write-Host '没给 -UserName：装完会停在设置助理，请在虚拟机窗口里完成'
        return
    }
    $null = Wait-Console $at $systemUp 7200 '装完并第一次开机'
    # 第一次开机停在设置助理；等它起来、开机时的活忙完再断电。
    Write-Host '系统已装好并第一次开机，稍等后断电去放首次开机配置'
    Start-Sleep -Seconds 60
    Stop-Vm
}
Set-FirstBoot
$ip = Invoke-FirstBoot
Complete-Vm $ip
$plain = $null
exit 0
