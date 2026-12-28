# VMware Workstation 的 macOS 解锁：unlocker（sonyps5201314/unlocker，DrDonk/unlocker 的 fork）给 vmware-vmx
# 补上 Apple SMC 的 OSK，在 vmwarebase.dll 的客体类型表里打开 macOS（新建虚拟机时可选 macOS）。
# 这里先查 vmware-vmx 里有没有 OSK，有就什么也不做；没有就取 unlock.exe（发布包里带着编好的，源码树里
# 用钉住的提交现编，要 git 与 Go），以管理员运行（弹一次 UAC）。unlock 会先停掉 VMware 的服务，有虚拟机
# 开着时拒绝执行；VMware 升级会覆盖打过补丁的文件，升级后再运行一次。
#
#   scripts\unlocker.ps1          查，没解锁就解锁
#   scripts\unlocker.ps1 -Check   只查：已解锁返回 0，否则 1
#   scripts\unlocker.ps1 -Build   只编 unlock.exe（发布构建用），输出它所在的目录
#Requires -Version 7.2
[CmdletBinding(PositionalBinding = $false)]
param(
    [switch]$Check,
    [switch]$Build
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
# 钉住的 fork 提交（main，4.2.9）
$commit = 'c8dbb4d6b5b7d0bab46bba3ce38a2533a42f7a52'

function Test-Unlocked {
    $dir = (Get-ItemProperty 'HKLM:\SOFTWARE\VMware, Inc.\VMware Workstation' -ErrorAction SilentlyContinue).InstallPath
    if (-not $dir) { $dir = 'C:\Program Files\VMware\VMware Workstation\' }
    $vmx = Join-Path $dir 'x64\vmware-vmx.exe'
    if (-not (Test-Path $vmx)) { throw "没找到 $vmx：先装 VMware Workstation" }
    $s = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($vmx))
    $s.Contains('ourhardworkbythesewordsguardedpl') -and $s.Contains('easedontsteal(c)AppleComputerInc')
}

# unlock.exe 按自己所在目录的上一级找 iso\darwin*.iso（macOS 的 VMware Tools，复制进 VMware 的安装目录），
# 所以布局同 unlocker 的发布包：<dir>\windows\unlock.exe、<dir>\iso\。
function Get-Unlocker {
    $packaged = Join-Path $PSScriptRoot 'unlocker'
    if (Test-Path (Join-Path $packaged 'windows\unlock.exe')) { return $packaged }
    $dir = Join-Path $root 'target\unlocker'
    $exe = Join-Path $dir 'windows\unlock.exe'
    $stamp = Join-Path $dir 'commit'
    if ((Test-Path $exe) -and (Test-Path $stamp) -and (Get-Content $stamp) -eq $commit) { return $dir }
    foreach ($t in 'git', 'go') {
        if (-not (Get-Command $t -ErrorAction SilentlyContinue)) { throw "编 unlocker 要 $t（Go：https://go.dev/dl/）" }
    }
    $src = Join-Path $dir 'src'
    if (-not (Test-Path (Join-Path $src '.git'))) {
        git clone -q --no-checkout https://github.com/sonyps5201314/unlocker $src
        if ($LASTEXITCODE) { throw "克隆 unlocker 失败（$LASTEXITCODE）" }
    }
    git -C $src cat-file -e "$commit^{commit}" 2>$null
    if ($LASTEXITCODE) { git -C $src fetch -q origin main; if ($LASTEXITCODE) { throw "取 unlocker 失败（$LASTEXITCODE）" } }
    git -C $src checkout -q --force --detach $commit
    if ($LASTEXITCODE) { throw "检出 unlocker $commit 失败（$LASTEXITCODE）" }
    Push-Location $src
    try {
        # 一次 go build 编三个命令（各包并行编）；-o 给的是目录（以分隔符结尾），exe 按包名放进去。
        go build -trimpath -o "$(Join-Path $dir 'windows')\" ./commands/unlock ./commands/check ./commands/relock
        if ($LASTEXITCODE) { throw "编 unlocker 失败（$LASTEXITCODE）" }
    } finally { Pop-Location }
    New-Item -ItemType Directory -Force (Join-Path $dir 'iso') | Out-Null
    Copy-Item (Join-Path $src 'iso\darwin*.iso') (Join-Path $dir 'iso')
    Copy-Item (Join-Path $src 'LICENSE') (Join-Path $dir 'LICENSE')
    Set-Content -Path $stamp -Value $commit
    $dir
}

if ($Build) { return Get-Unlocker }
if (Test-Unlocked) {
    Write-Host 'VMware 已解锁（vmware-vmx 带 Apple SMC 的 OSK）'
    if ($Check) { exit 0 }
    return
}
if ($Check) { Write-Host 'VMware 未解锁：运行 scripts\unlocker.ps1'; exit 1 }

$exe = Join-Path (Get-Unlocker) 'windows\unlock.exe'
$log = Join-Path ([IO.Path]::GetTempPath()) "vmware-vgpu-unlock-$PID.log"
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if ($admin) {
    $env:UNLOCK_QUIET = '1'
    & $exe | Tee-Object -FilePath $log | Out-Host
} else {
    Write-Host '以管理员运行 unlock（UAC）……'
    # 提权的进程不继承这里的环境变量，在它自己的命令里设 UNLOCK_QUIET（不等回车）。
    $cmd = "`$env:UNLOCK_QUIET = '1'; & '$($exe.Replace("'", "''"))' *> '$($log.Replace("'", "''"))'"
    $shell = (Get-Process -Id $PID).Path
    $enc = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($cmd))
    Start-Process -FilePath $shell -Verb RunAs -Wait -WindowStyle Hidden -ArgumentList "-NoProfile -EncodedCommand $enc"
    if (Test-Path $log) { Get-Content $log | Out-Host }
}
Remove-Item $log -ErrorAction SilentlyContinue
if (-not (Test-Unlocked)) { throw 'unlock 之后 vmware-vmx 仍没有 OSK：见上面 unlock 的输出（有虚拟机开着时它不打补丁）' }
Write-Host 'VMware 已解锁'
