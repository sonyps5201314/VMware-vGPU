# 按本包的客体驱动重做一台虚拟机的 OpenCore 引导盘（OpenCore.vmdk，客体 kext 由它注入）。
# 发布包经 vgpu-update 更新后，启动器（vmx-launcher）在这台虚拟机开机前、看到 OpenCore.stamp 记的包版本与本包的
# VERSION 不同时调用本脚本；也可在虚拟机关着时手动运行。
#
# 用法：scripts\refresh-bootdisk.ps1 -VmDir <虚拟机目录> [-Force] [-Guest <客体包的 guest 目录>]
#   身份取自虚拟机目录里的 identity.json（new-vm.ps1 生成），不变，Apple ID 等不会把它当成另一台机器；
#   虚拟机目录里有 vmware-tools\vmhgfs.kext（VMware Tools 的共享文件夹驱动）就一并注入。
#   语言与内核串口日志取自 OpenCore.stamp（install-macos-vm.ps1 收尾时写；没有就按系统语言、不开串口日志）。
#   先做到虚拟机目录下的临时目录，成了再换上，最后写 OpenCore.stamp。-Force 版本相同也重做。
#Requires -Version 5.1
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(Mandatory)] [string]$VmDir,
    [switch]$Force,
    [string]$Guest
)
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot 'common.psm1') -Force
Initialize-Script
$root = Split-Path -Parent $PSScriptRoot
$versionFile = Join-Path $root 'VERSION'
$version = if (Test-Path $versionFile) { (Get-Content -Raw $versionFile).Trim() } else { 'dev' }
$VmDir = (Resolve-Path $VmDir).Path
$identity = Join-Path $VmDir 'identity.json'
if (-not (Test-Path $identity)) { throw "$VmDir 里没有 identity.json：引导盘不是本项目做的，不动" }
if (Get-ChildItem -Path $VmDir -Filter 'OpenCore*.lck' -ErrorAction SilentlyContinue) { throw "$VmDir 的引导盘正被虚拟机用着（有 .lck），关机后再做" }

$stampFile = Join-Path $VmDir 'OpenCore.stamp'
$stamp = @{}
if (Test-Path $stampFile) {
    foreach ($l in Get-Content $stampFile) { if ($l -match '^\s*([^=]+?)\s*=\s*(.*)$') { $stamp[$Matches[1]] = $Matches[2].Trim() } }
}
if (-not $Force -and $stamp.version -eq $version) { "引导盘已是 $version 做的"; return }
$language = $stamp.language
if (-not $language) { $language = if ((Get-Culture).Name -like 'zh-*') { 'zh-Hans:252' } else { 'en-US:0' } }
$serial = $stamp.serial -eq '1'

# 客体包：发布包里在 guest\，源码树里是 out\guest\（与 make-opencore.ps1 相同）。
$guest = if ($Guest) { $Guest } elseif (Test-Path (Join-Path $root 'guest\ReimsVmwarePci.kext')) { Join-Path $root 'guest' } else { Join-Path $root 'out\guest' }
$tmp = Join-Path $VmDir 'OpenCore.refresh'
Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
New-Item -ItemType Directory $tmp | Out-Null
try {
    $oc = @{ Output = (Join-Path $tmp 'OpenCore.vmdk'); IdentityFile = $identity; Guest = $guest; Language = $language }
    if ($serial) { $oc.SerialLog = $true }
    # VMware Tools 的共享文件夹驱动（install-macos-vm.ps1 收尾时从客体取回）照旧注入
    $hgfs = Join-Path $VmDir 'vmware-tools\vmhgfs.kext'
    if (Test-Path -LiteralPath (Join-Path $hgfs 'Contents\Info.plist')) { $oc.ExtraKext = @($hgfs) }
    & (Join-Path $PSScriptRoot 'make-opencore.ps1') @oc | Out-Null
    foreach ($f in 'OpenCore-flat.vmdk', 'OpenCore.vmdk') { Move-Item -Force -LiteralPath (Join-Path $tmp $f) -Destination (Join-Path $VmDir $f) }
} finally {
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
}
Write-Utf8File $stampFile ((@("version=$version", "language=$language", "serial=$(if ($serial) { 1 } else { 0 })") -join "`r`n") + "`r`n")
"已按 $version 重做引导盘：$(Join-Path $VmDir 'OpenCore.vmdk')"
