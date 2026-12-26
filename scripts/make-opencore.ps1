# 生成 VMware 虚拟机的 OpenCore 引导盘：官方 OpenCore 1.0.8（reims-util 钉哈希下载），config 由 reims-util
# 生成后再合并 guest\opencore\vmware.plist；写出 OpenCore.vmdk（VMware 的描述符）与 OpenCore-flat.vmdk（数据）。
#
# 用法：scripts\make-opencore.ps1 [-Output <...\OpenCore.vmdk>] [-Guest <客体包的 guest 目录>]
#                                 [-Serial S -Mlb M -Uuid U -Rom R] [-IdentityFile 文件] [-BootArgs ...] [-VerboseBoot]
#                                 [-SerialLog]
#                                 [-ShowPicker [-Timeout 秒]] [-KeepSip] [-Language zh-Hans:252] [-AddDir 目录[,卷上目录]]
#   -Guest   CI/发布包里的 guest 目录：ReimsVmwarePci.kext 与 reims-set\（Graft、ReimsGraphics、RgfxGate）
#   身份     不给就由 reims-util 新生成（iMac20,1）。给一台已有的虚拟机换引导盘时，传它现在的序列号、MLB、
#            UUID（IOPlatformUUID）与 ROM，Apple ID 等才不会把它当成另一台机器。
#   -IdentityFile 身份存取的文件（JSON：model、serial、mlb、uuid、rom）：有就用其中没另给的几项，生成后把这次
#            用的写回去。scripts\new-vm.ps1 放在虚拟机目录（identity.json），以后重做引导盘身份不变
#   -ShowPicker 显示 OpenCore 的启动选单（默认不显示），-Timeout 秒后进默认项（默认 5，0 为一直等）
#   -SerialLog 内核日志与 panic 走串口（serial=1 debug=0x8），虚拟机的 serial0 接文件时用来查开机问题
#   -Language  安装器的语言与键盘（prev-lang:kbd，如 zh-Hans:252、en-US:0），恢复环境就不先问语言；
#              不给则照旧先问
#   -AddDir    把宿主的目录放进 OPENCORE 卷（reims-util --add-dir），恢复环境里 diskutil mount 后可用
#   -KeepSip   SIP 保持开启；默认关成 0x267：reims-util --disable-sip 的 0x67（上游实测的值）再加
#              CSR_ALLOW_UNAPPROVED_KEXTS（guest\opencore\sip-off.plist）。ad-hoc 签名的 VoodooHDA 要靠前者才能进
#              AuxKC，靠后者才不用在系统设置里批准（无人值守安装没人点）；Tahoe 没有 AppleHDA，不装它虚拟机里
#              一个音频设备都没有
#
# 虚拟机的网卡要用 vmxnet3（macOS 自带 AppleVmxnet3Ethernet）：e1000e 由 macOS 自带的 DriverKit
# AppleEthernetE1000 驱动时客体内存会被写坏，开机 30～110 秒内 pmap/APFS panic（evidence/2026-12-26/
# opencore-e1000e）；OC4VM 靠它的 Intel82574L.kext 绕开，我们不带这个 kext。
#
# 这是 RELEASE-PLAN.md OpenCore 计划的第 1 步：Lilu（DrDonk 1.7.3，读不到 board-id 时回退）、VirtualSMC、
# RestrictEvents（DrDonk 1.1.7）仍然加载，取自 OC4VM nextgen 钉住的提交并校验 SHA-256，第 2、3 步再去掉。
#Requires -Version 7.2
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
    [string]$BootArgs = 'keepsyms=1 tlbto_us=0 vti=9 clump_size=16 -lilubetaall',
    [switch]$VerboseBoot,
    [switch]$SerialLog,
    [switch]$ShowPicker,
    [ValidateRange(0, 600)] [int]$Timeout = 5,
    [switch]$KeepSip,
    [string]$Language,
    [string[]]$AddDir
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (-not $Output) { $Output = Join-Path $root 'artifacts\opencore\OpenCore.vmdk' }
# 客体包：发布包里解压在 guest\，源码树里是 out\guest\。
if (-not $Guest) {
    $Guest = if (Test-Path (Join-Path $root 'guest\ReimsVmwarePci.kext')) { Join-Path $root 'guest' } else { Join-Path $root 'out\guest' }
}

# 第三方 kext：OC4VM nextgen 10fb020 里的包（与 d96aa00 逐字节相同）；VirtualSMC 先取 acidanthera 官方发布。
$oc4vm = 'https://raw.githubusercontent.com/DrDonk/OC4VM/10fb020ebab18786a063f9321e16c802cad1f7cb/software'
$thirdParty = @(
    @{ Kext = 'Lilu.kext'; Min = '8.0.0'; Zip = 'Lilu-1.7.3-RELEASE.zip'
       Sha256 = '163d03ebd3b9ee7edce653102cd60daa3a906e010f185b3b341be07056923dd0'
       Urls = @("$oc4vm/DrDonk/Lilu-1.7.3-RELEASE.zip") },
    @{ Kext = 'VirtualSMC.kext'; Min = '8.0.0'; Zip = 'VirtualSMC-1.3.7-RELEASE.zip'
       Sha256 = '12f1d379969f926306fa92d94ddbf33b32b31176589dc42089d864a26b31b700'
       Urls = @('https://github.com/acidanthera/VirtualSMC/releases/download/1.3.7/VirtualSMC-1.3.7-RELEASE.zip',
                "$oc4vm/acidanthera/VirtualSMC-1.3.7-RELEASE.zip") },
    @{ Kext = 'RestrictEvents.kext'; Min = '20.3.0'; Zip = 'RestrictEvents-1.1.7-RELEASE.zip'
       Sha256 = '98a8a2e2b6d95ddc79cc9b1bee506e20643cc092b2588f480f33c07cb8250c15'
       Urls = @("$oc4vm/DrDonk/RestrictEvents-1.1.7-RELEASE.zip") }
)
# 我们的与上游的 kext，按 Kernel > Add 的顺序；上游三个的内核范围同 reims-set\set.toml。
$ours = @(
    @{ Path = Join-Path $Guest 'ReimsVmwarePci.kext'; Min = '20.0.0' },
    @{ Path = Join-Path $Guest 'reims-set\Graft.kext'; Min = '20.0.0' },
    @{ Path = Join-Path $Guest 'reims-set\ReimsGraphics.kext'; Min = '20.0.0' },
    @{ Path = Join-Path $Guest 'reims-set\RgfxGate.kext'; Min = '20.0.0' }
)
foreach ($k in $ours) {
    if (-not (Test-Path (Join-Path $k.Path 'Contents\Info.plist'))) {
        throw "没有 $($k.Path)：-Guest 给客体包（CI 的 guest-x86_64 或发布包）里的 guest 目录"
    }
}

# 下载一个钉了哈希的文件到缓存（已在且哈希对就不再下）；每个地址重试几次，哈希不对的不留。
function Get-Pinned([hashtable]$p, [string]$dir) {
    $file = Join-Path $dir $p.Zip
    if ((Test-Path $file) -and (Get-FileHash -Algorithm SHA256 $file).Hash -eq $p.Sha256) { return $file }
    foreach ($url in $p.Urls) {
        for ($i = 1; $i -le 4; $i++) {
            try {
                Invoke-WebRequest -Uri $url -OutFile "$file.part" -UseBasicParsing -TimeoutSec 300
                $got = (Get-FileHash -Algorithm SHA256 "$file.part").Hash
                if ($got -eq $p.Sha256) { Move-Item -Force "$file.part" $file; return $file }
                Write-Warning "$url 的 SHA-256 是 $got，不是钉住的 $($p.Sha256)，不用"
                break
            } catch {
                Write-Warning "$url 第 $i 次下载失败：$($_.Exception.Message)"
                Start-Sleep -Seconds (2 * $i)
            }
        }
    }
    Remove-Item -ErrorAction SilentlyContinue "$file.part"
    throw "下不到 $($p.Zip)（SHA-256 $($p.Sha256)）：可以用别的工具下好放到 $dir"
}

$cache = Join-Path $env:LOCALAPPDATA 'VMware-vGPU\kexts'
New-Item -ItemType Directory -Force $cache | Out-Null
$kextArgs = @()
foreach ($p in $thirdParty) {
    $zip = Get-Pinned $p $cache
    $out = Join-Path $cache ([IO.Path]::GetFileNameWithoutExtension($p.Zip))
    if (-not (Test-Path (Join-Path $out '.done'))) {
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $out
        Expand-Archive -Path $zip -DestinationPath $out
        New-Item -ItemType File (Join-Path $out '.done') | Out-Null
    }
    $kext = Get-ChildItem -Path $out -Recurse -Directory -Filter $p.Kext |
        Where-Object { $_.FullName -notmatch '\.dSYM' } | Select-Object -First 1
    if (-not $kext) { throw "$($p.Zip) 里没有 $($p.Kext)" }
    $kextArgs += @('--add-kext', "$($kext.FullName),$($p.Min)")
}
foreach ($k in $ours) { $kextArgs += @('--add-kext', "$((Resolve-Path $k.Path).Path),$($k.Min)") }

if (-not $ReimsUtil) {
    Import-Module (Join-Path $PSScriptRoot 'reims-util.psm1') -Force
    $ReimsUtil = Get-ReimsUtil
}

$ocArgs = @('opencore', '-o', $Output, '--model', 'iMac20,1', '--timeout', "$Timeout", '--boot-args', $BootArgs,
    # VMware 把宿主 CPU 原样给客体；reims-util 隐藏 VM 的那两条内核补丁在我们的客体上开机 panic
    # （evidence/2026-12-23/apple-id），第 1 步仍由 RestrictEvents 的 novmm 隐藏。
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
if (-not $KeepSip) { $ocArgs += @('--disable-sip', '--merge-config', (Join-Path $root 'guest\opencore\sip-off.plist')) }
if ($Language) { $ocArgs += @('--prev-lang', $Language) }
foreach ($d in $AddDir) { $ocArgs += @('--add-dir', $d) }
if ($ShowPicker) { $ocArgs += '--show-picker' }
# --json：进度与结果是 JSON 行（结果里有这次用的身份），这里只转述步骤。
$result = $null
$failure = $null
& $ReimsUtil --json @ocArgs | ForEach-Object {
    $e = $_ | ConvertFrom-Json
    switch ($e.event) {
        'step' { Write-Host $e.message }
        'note' { Write-Host $e.message }
        'done' { $result = $e.result }
        'error' { $failure = $e.message }
    }
}
if ($LASTEXITCODE -or -not $result) { throw "reims-util opencore 失败（$LASTEXITCODE）：$failure" }
$s = $result.smbios
if ($IdentityFile) {
    [ordered]@{ model = $s.model; serial = $s.serial; mlb = $s.mlb; uuid = $s.uuid; rom = $s.rom } |
        ConvertTo-Json | Set-Content -Encoding utf8 $IdentityFile
    Write-Host "身份（$($s.model)）存在 $IdentityFile"
} else {
    Write-Host "SMBIOS：$($s.model)，序列号 $($s.serial)，MLB $($s.mlb)，UUID $($s.uuid)，ROM $($s.rom)"
}
