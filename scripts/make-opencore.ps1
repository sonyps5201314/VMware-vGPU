# 生成 VMware 虚拟机的 OpenCore 引导盘：官方 OpenCore 1.0.8（reims-util 钉哈希下载），config 由 reims-util
# 生成后再合并 guest\opencore\vmware.plist；写出 OpenCore.vmdk（VMware 的描述符）与 OpenCore-flat.vmdk（数据）。
#
# 用法：scripts\make-opencore.ps1 [-Output <...\OpenCore.vmdk>] [-Guest <客体包的 guest 目录>]
#                                 [-Serial S -Mlb M -Uuid U -Rom R] [-IdentityFile 文件] [-BootArgs ...] [-VerboseBoot]
#                                 [-SerialLog]
#                                 [-ShowPicker [-Timeout 秒]] [-DisableSip] [-Language zh-Hans:252] [-AddDir 目录[,卷上目录]]
#                                 [-ExtraKext <kext 目录>...]
#   -Guest   CI/发布包里的 guest 目录：ReimsVmwarePci.kext、reims-set\（Graft、ReimsGraphics、RgfxGate）与 VoodooHDA.kext
#   身份     不给就由 reims-util 新生成（iMac20,1）。给一台已有的虚拟机换引导盘时，传它现在的序列号、MLB、
#            UUID（IOPlatformUUID）与 ROM，Apple ID 等才不会把它当成另一台机器。
#   -IdentityFile 身份存取的文件（JSON：model、serial、mlb、uuid、rom）：有就用其中没另给的几项，生成后把这次
#            用的写回去。scripts\new-vm.ps1 放在虚拟机目录（identity.json），以后重做引导盘身份不变
#   -ShowPicker 显示 OpenCore 的启动选单（默认不显示），-Timeout 秒后进默认项（默认 5，0 为一直等）
#   -SerialLog 内核日志与 panic 走串口（serial=1 debug=0x8），虚拟机的 serial0 接文件时用来查开机问题
#   -Language  安装器的语言与键盘（prev-lang:kbd，如 zh-Hans:252、en-US:0），恢复环境就不先问语言；
#              不给则照旧先问
#   -ExtraKext 另外注入的 kext（排在我们的之后）：虚拟机目录里 vmware-tools\vmhgfs.kext（VMware Tools 的共享文件夹，
#              装系统时从用户自己的 darwin.iso 取出，install-macos-vm.ps1 收尾时取回宿主）。只依赖 KPI 的才行
#   -AddDir    把宿主的目录放进 OPENCORE 卷（reims-util --add-dir），恢复环境里 diskutil mount 后可用
#   -DisableSip 由 reims-util --disable-sip 把 SIP 关成 0x67（上游实测的值），调试用。默认开着，同真 Mac 与 reims-util
#              的默认：引导盘里的 kext 都由 OpenCore 注入，用不着关 SIP
#
# 虚拟机的网卡要用 vmxnet3（macOS 自带 AppleVmxnet3Ethernet）：e1000e 由 macOS 自带的 DriverKit
# AppleEthernetE1000 驱动时客体内存会被写坏，开机 30～110 秒内 pmap/APFS panic（evidence/2026-12-26/
# opencore-e1000e）；OC4VM 靠它的 Intel82574L.kext 绕开，我们不带这个 kext。
#
# 引导盘里没有 Lilu 一类的第三方 kext（RELEASE-PLAN.md OpenCore 计划第 2、3 步，evidence/2026-12-26/no-lilu）：SMC 用
# VMware 自己的（new-vm.ps1 写 smc.present = "TRUE"，unlocker 补上 OSK），kern.hv_vmm_present 由 nub 经 Graft 只对系统
# 更新答 1（guest\vmware-pci\ReimsVmPresent.cpp），不再要 VirtualSMC、RestrictEvents 与 Lilu。
# 声卡驱动 VoodooHDA 用上游给引导器注入的版本（IOAudioFamily 编在 kext 里，guest\voodoohda\Makefile），与我们的
# kext 一样由 OpenCore 注入：不进 AuxKC，不用在系统设置里批准，SIP 也不用关。
#Requires -Version 5.1
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Output,
    [string]$Guest,
    [string]$ReimsUtil,
    [string]$Serial,
    [string]$Mlb,
    [string]$Uuid,
    [string]$Rom,
    [string]$IdentityFile,
    [string]$BootArgs = 'keepsyms=1 tlbto_us=0 vti=9 clump_size=16',
    [switch]$VerboseBoot,
    [switch]$SerialLog,
    [switch]$ShowPicker,
    [ValidateRange(0, 600)] [int]$Timeout = 5,
    [switch]$DisableSip,
    [string]$Language,
    [string[]]$AddDir,
    [string[]]$ExtraKext
)
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot 'common.psm1') -Force
Initialize-Script
$root = Split-Path -Parent $PSScriptRoot
if (-not $Output) { $Output = Join-Path $root 'artifacts\opencore\OpenCore.vmdk' }
# 客体包：发布包里解压在 guest\，源码树里是 out\guest\。
if (-not $Guest) {
    $Guest = if (Test-Path (Join-Path $root 'guest\ReimsVmwarePci.kext')) { Join-Path $root 'guest' } else { Join-Path $root 'out\guest' }
}

# 引导盘里的 kext，按 Kernel > Add 的顺序（被依赖的在前）：nub 链接 Graft 的接口，排在它之后；
# 上游三个的内核范围同 reims-set\set.toml。VoodooHDA 只依赖 IOPCIFamily，放最后（上游测的是 macOS 11～26）。
$ours = @(
    @{ Path = Join-Path $Guest 'reims-set\Graft.kext'; Min = '20.0.0' },
    @{ Path = Join-Path $Guest 'ReimsVmwarePci.kext'; Min = '20.0.0' },
    @{ Path = Join-Path $Guest 'reims-set\ReimsGraphics.kext'; Min = '20.0.0' },
    @{ Path = Join-Path $Guest 'reims-set\RgfxGate.kext'; Min = '20.0.0' }
)
foreach ($k in $ours) {
    if (-not (Test-Path (Join-Path $k.Path 'Contents\Info.plist'))) {
        throw "没有 $($k.Path)：-Guest 给客体包（CI 的 guest-x86_64 或发布包）里的 guest 目录"
    }
}
# Tahoe 没有 AppleHDA，没有 VoodooHDA 虚拟机里一个音频设备都没有（Safari 也就播不了视频）。
$voodoo = Join-Path $Guest 'VoodooHDA.kext'
if (Test-Path (Join-Path $voodoo 'Contents\Info.plist')) { $ours += @{ Path = $voodoo; Min = '20.0.0' } }
else { Write-Warning "客体包里没有 VoodooHDA.kext（$voodoo）：虚拟机没有声音设备" }
foreach ($x in $ExtraKext) {
    if (-not (Test-Path (Join-Path $x 'Contents\Info.plist'))) { throw "-ExtraKext 给的 $x 不是 kext" }
    $ours += @{ Path = $x; Min = '20.0.0' }
}
$kextArgs = @()
foreach ($k in $ours) { $kextArgs += @('--add-kext', "$((Resolve-Path $k.Path).Path),$($k.Min)") }

if (-not $ReimsUtil) {
    Import-Module (Join-Path $PSScriptRoot 'reims-util.psm1') -Force
    $ReimsUtil = Get-ReimsUtil
}

$ocArgs = @('opencore', '-o', $Output, '--model', 'iMac20,1', '--timeout', "$Timeout", '--boot-args', $BootArgs,
    # VMware 把宿主 CPU 原样给客体；reims-util 隐藏 VM 的那两条内核补丁在我们的客体上开机 panic
    # （evidence/2026-12-23/apple-id），由 nub 经 Graft 隐藏。
    '--no-cpuid-spoof', '--show-vm', '--no-ovmf',
    '--merge-config', (Join-Path $root 'guest\opencore\vmware.plist')) + $kextArgs
if ($IdentityFile -and (Test-Path $IdentityFile)) {
    $id = Get-Content -Raw $IdentityFile | ConvertFrom-Json
    if (-not $Serial) { $Serial = $id.serial }
    if (-not $Mlb) { $Mlb = $id.mlb }
    if (-not $Uuid) { $Uuid = $id.uuid }
    if (-not $Rom) { $Rom = $id.rom }
}
if ($Serial) { $ocArgs += @('--serial', $Serial) }
if ($Mlb) { $ocArgs += @('--mlb', $Mlb) }
if ($Uuid) { $ocArgs += @('--uuid', $Uuid) }
if ($Rom) { $ocArgs += @('--rom', $Rom) }
if ($SerialLog) { $ocArgs[$ocArgs.IndexOf('--boot-args') + 1] = "$BootArgs serial=1 debug=0x8" }
if ($VerboseBoot) { $ocArgs += '--verbose-boot' }
if ($DisableSip) { $ocArgs += '--disable-sip' }
if ($Language) { $ocArgs += @('--prev-lang', $Language) }
foreach ($d in $AddDir) { $ocArgs += @('--add-dir', $d) }
if ($ShowPicker) { $ocArgs += '--show-picker' }
# --json：进度与结果是 JSON 行（结果里有这次用的身份），这里只转述步骤。
$r = @{ result = $null; failure = $null }
Invoke-Native $ReimsUtil (@('--json') + $ocArgs) -OnLine {
    param($line)
    $e = $line | ConvertFrom-Json
    switch ($e.event) {
        'step' { Write-Host $e.message }
        'note' { Write-Host $e.message }
        'done' { $r.result = $e.result }
        'error' { $r.failure = $e.message }
    }
}
$result = $r.result
if ($LASTEXITCODE -or -not $result) { throw "reims-util opencore 失败（$LASTEXITCODE）：$($r.failure)" }
$s = $result.smbios
if ($IdentityFile) {
    Write-Utf8File $IdentityFile ([ordered]@{ model = $s.model; serial = $s.serial; mlb = $s.mlb; uuid = $s.uuid; rom = $s.rom } | ConvertTo-Json)
    Write-Host "身份（$($s.model)）存在 $IdentityFile"
} else {
    Write-Host "SMBIOS：$($s.model)，序列号 $($s.serial)，MLB $($s.mlb)，UUID $($s.uuid)，ROM $($s.rom)"
}
