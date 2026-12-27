# 新建一台 VMware Workstation 的 macOS 虚拟机：写 vmx、建系统盘、挂 OpenCore 引导盘与安装盘。
# 只创建新文件，不开机。
#
# 用法：scripts\new-vm.ps1 -Path <虚拟机目录> [-Name <显示名>] [-Installer <安装盘 .img 或 .vmdk>]
#                          [-OpenCore <引导盘 .vmdk>] [-MemoryMB 8192] [-Cores 8] [-DiskGB 128]
#                          [-Language zh-Hans:252] [-Guest <客体包的 guest 目录>] [-SerialLog] [-VncPort 5971]
#   -Path      不存在或为空的目录
#   -Installer reims-util offline-installer 写的 .img（或它的 --vmdk 描述符）。.img 在别处时，在虚拟机目录里
#              写一个指向它的只读描述符，镜像本身不复制、不写。挂在 USB 上，恢复环境里是外置盘。
#   -OpenCore  不给就用 scripts\make-opencore.ps1 在虚拟机目录里新做一个（新身份，iMac20,1），卷上的
#              VMware-vGPU 目录带着 guest\vmware-setup（恢复环境里的安装与首次开机配置，见 install-macos-vm.ps1）；
#              身份存在虚拟机目录的 identity.json，以后重做引导盘（make-opencore.ps1 -IdentityFile）身份不变
#   -Cores     1 个插槽的核数：关于本机按 Core i9 与每插槽核数取处理器名，Apple 的表里只有 6、8、10 核
#   -SerialLog 串口接到虚拟机目录的 console.log；做引导盘时也加 serial=1 debug=0x8
#   -VncPort   打开 vmx 自带的 VNC（只监听 127.0.0.1，无密码），供安装时由宿主发按键；装完要去掉
#
# 设置取自测试客体验证过的（evidence/2026-12-26/opencore-e1000e 等）：网卡 vmxnet3（e1000e 由 macOS 的
# DriverKit 驱动时会写坏客体内存）；HD Audio 的 maxPeriodSizeMS 5 与 dmaRateGain（声音不卡）；SATA 两口只接
# 系统盘、无光驱（开机不慢）；内存至少 8 GiB（Reims 设备借用的客体 RAM 在 8 GiB 以内的固定地址）。
#Requires -Version 5.1
[CmdletBinding(PositionalBinding = $false)]
param(
    [Parameter(Mandatory)] [string]$Path,
    [string]$Name,
    [string]$Installer,
    [string]$OpenCore,
    [int]$MemoryMB = 8192,
    [ValidateRange(1, 64)] [int]$Cores = 8,
    [ValidateRange(40, 8192)] [int]$DiskGB = 128,
    [string]$Language,
    [string]$Guest,
    [switch]$SerialLog,
    [ValidateRange(0, 65535)] [int]$VncPort = 0
)
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot 'common.psm1') -Force
Initialize-Script
$root = Split-Path -Parent $PSScriptRoot

if ($MemoryMB -lt 8192) { throw "内存至少 8192 MB：Reims 设备借用的客体 RAM 在 0x1F8000000～0x240000000" }
if ($Cores -notin 6, 8, 10) { Write-Warning "$Cores 核时关于本机显示未知处理器（Apple 的表里 Core i9 只有 6、8、10 核）" }

$vmware = (Get-ItemProperty 'HKLM:\SOFTWARE\VMware, Inc.\VMware Workstation' -ErrorAction SilentlyContinue).InstallPath
if (-not $vmware) { $vmware = 'C:\Program Files\VMware\VMware Workstation\' }
$vdisk = Join-Path $vmware 'vmware-vdiskmanager.exe'
if (-not (Test-Path $vdisk)) { throw "没找到 $vdisk：要先装 VMware Workstation" }
# macOS 客体要 VMware 已由 unlocker 解锁：vgpu-setup --unlock 查，没解锁就解锁（不是管理员时弹一次 UAC）。
$setup = Join-Path $root 'vgpu-setup.exe'
if (-not (Test-Path $setup)) { $setup = Join-Path $root 'target\vmx-launcher\vgpu-setup.exe' }
if (-not (Test-Path $setup)) { throw "没有 vgpu-setup.exe（$setup）：源码树里先运行 scripts\build.ps1" }
Invoke-Native $setup @('--unlock') -Check | ForEach-Object { Write-Host $_ }
# 客体包：发布包里解压在 guest\，源码树里是 out\guest\（scripts\build.ps1 或 CI 的 guest-x86_64）。
if (-not $Guest) {
    $Guest = if (Test-Path (Join-Path $root 'guest\ReimsVmwarePci.kext')) { Join-Path $root 'guest' } else { Join-Path $root 'out\guest' }
}

if ((Test-Path $Path) -and (Get-ChildItem -Force $Path | Select-Object -First 1)) { throw "$Path 不是空目录" }
New-Item -ItemType Directory -Force $Path | Out-Null
$Path = (Resolve-Path $Path).Path
if (-not $Name) { $Name = Split-Path -Leaf $Path }
$file = ($Name -replace '[\\/:*?"<>|]', '_')

# 系统盘：SATA，单文件可增长。
$disk = "$file.vmdk"
$null = Invoke-Native $vdisk @('-c', '-s', "${DiskGB}GB", '-a', 'sata', '-t', '0', (Join-Path $Path $disk)) -Check

# OpenCore 引导盘
if ($OpenCore) {
    $oc = (Resolve-Path $OpenCore).Path
} else {
    $oc = Join-Path $Path 'OpenCore.vmdk'
    $ocArgs = @{ Output = $oc; IdentityFile = (Join-Path $Path 'identity.json')
                 AddDir = @("$(Join-Path $root 'guest\vmware-setup'),VMware-vGPU") }
    # 客体包里的 VoodooHDA 一起带上，首次开机装进 AuxKC（firstboot.sh）。
    $voodoo = Join-Path $Guest 'VoodooHDA.kext'
    if (Test-Path (Join-Path $voodoo 'Contents\Info.plist')) { $ocArgs.AddDir += "$voodoo,VMware-vGPU/VoodooHDA.kext" }
    else { Write-Warning "客体包里没有 VoodooHDA.kext（$voodoo），装好的虚拟机没有声音设备" }
    $ocArgs.Guest = $Guest
    if ($Language) { $ocArgs.Language = $Language }
    if ($SerialLog) { $ocArgs.SerialLog = $true }
    & (Join-Path $PSScriptRoot 'make-opencore.ps1') @ocArgs | Out-Host
}

# 安装盘：.img 写一个只读的 monolithicFlat 描述符（与 reims-util --vmdk 写的同样格式，只是 extent 用绝对路径、
# 访问方式 RDONLY），.vmdk 直接用。
$inst = $null
if ($Installer) {
    $img = (Resolve-Path $Installer).Path
    if ($img -like '*.vmdk') {
        $inst = $img
    } else {
        $len = (Get-Item $img).Length
        if ($len % 512) { throw "$img 的大小不是 512 字节的整数倍" }
        $sectors = $len / 512
        $cyl = [math]::Min([math]::Floor($sectors / (255 * 63)), 65535)
        $cid = '{0:x8}' -f (Get-Random -Minimum 1 -Maximum ([int]::MaxValue))
        $inst = Join-Path $Path 'Installer.vmdk'
        @(
            '# Disk DescriptorFile'
            'version=1'
            'encoding="UTF-8"'
            "CID=$cid"
            'parentCID=ffffffff'
            'createType="monolithicFlat"'
            ''
            '# Extent description'
            "RDONLY $sectors FLAT `"$img`" 0"
            ''
            '# The Disk Data Base'
            '#DDB'
            ''
            'ddb.adapterType = "lsilogic"'
            "ddb.geometry.cylinders = `"$cyl`""
            'ddb.geometry.heads = "255"'
            'ddb.geometry.sectors = "63"'
            'ddb.virtualHWVersion = "4"'
        ) -join "`n" | ForEach-Object { Write-Utf8File $inst $_ }
    }
}

function Get-RelativeOrFull([string]$p) {
    if ((Split-Path -Parent $p) -eq $Path) { return Split-Path -Leaf $p }
    return $p
}

$vmx = [ordered]@{
    '.encoding' = 'UTF-8'
    'config.version' = '8'
    'virtualHW.version' = '21'
    'virtualHW.productCompatibility' = 'hosted'
    'displayName' = $Name
    'guestOS' = 'darwin24-64'
    'firmware' = 'efi'
    # 固件只从 USB 启动，即总是先进 OpenCore（usb_xhci:0），再由它启动 SATA 上的系统。否则 NVRAM 新建时
    # （或引导盘换过分区 GUID，固件记的 OpenCore 启动项失效时）固件会直接启动系统盘，绕过 OpenCore：
    # 借给 Reims 设备的客体 RAM 没保留，开机即 panic。类名取自 vmware-vmx 26.5.0 的解析表（allow:/deny: 加
    # net、usb、cd、hd、fd、efishell 等）。
    'bios.bootDeviceClasses' = 'allow:usb'
    'uefi.secureBoot.enabled' = 'FALSE'
    'memsize' = "$MemoryMB"
    'numvcpus' = "$Cores"
    'cpuid.coresPerSocket' = "$Cores"
    'vhv.enable' = 'FALSE'
    'vpmc.enable' = 'FALSE'
    'vvtd.enable' = 'FALSE'
    'hpet0.present' = 'TRUE'
    'ich7m.present' = 'TRUE'
    # SMC 用 VMware 自己的：unlocker 解锁后 vmware-vmx 回答 OSK（OpenCore 不带 VirtualSMC）。
    'smc.present' = 'TRUE'
    'svga.vramSize' = '268435456'
    'powerType.powerOff' = 'soft'
    'powerType.powerOn' = 'soft'
    'powerType.reset' = 'soft'
    'powerType.suspend' = 'soft'
    'priority.grabbed' = 'high'
    'priority.ungrabbed' = 'high'
    'pciBridge0.present' = 'TRUE'
    'pciBridge4.present' = 'TRUE'
    'pciBridge4.virtualDev' = 'pcieRootPort'
    'pciBridge4.functions' = '8'
    'pciBridge5.present' = 'TRUE'
    'pciBridge5.virtualDev' = 'pcieRootPort'
    'pciBridge5.functions' = '8'
    'pciBridge6.present' = 'TRUE'
    'pciBridge6.virtualDev' = 'pcieRootPort'
    'pciBridge6.functions' = '8'
    'pciBridge7.present' = 'TRUE'
    'pciBridge7.virtualDev' = 'pcieRootPort'
    'pciBridge7.functions' = '8'
    'vmci0.present' = 'TRUE'
    'floppy0.present' = 'FALSE'
    'sata0.present' = 'TRUE'
    'sata0.numPorts' = '2'
    'sata0:0.present' = 'TRUE'
    'sata0:0.fileName' = $disk
    'usb.present' = 'TRUE'
    'usb.vbluetooth.startConnected' = 'FALSE'
    'usb.quirks.darwinVendor45' = 'FALSE'
    'usb_xhci.present' = 'TRUE'
    'usb_xhci:0.present' = 'TRUE'
    'usb_xhci:0.deviceType' = 'disk'
    'usb_xhci:0.fileName' = (Get-RelativeOrFull $oc)
    'usb_xhci:0.port' = '0'
    'usb_xhci:0.parent' = '-1'
    'usb_xhci:0.speed' = '16'
    'ethernet0.present' = 'TRUE'
    'ethernet0.virtualDev' = 'vmxnet3'
    'ethernet0.connectionType' = 'nat'
    'ethernet0.addressType' = 'generated'
    'ethernet0.startConnected' = 'TRUE'
    'ethernet0.linkStatePropagation.enable' = 'TRUE'
    'sound.present' = 'TRUE'
    'sound.virtualDev' = 'hdaudio'
    'sound.autoDetect' = 'TRUE'
    'sound.fileName' = '-1'
    # 周期 5 ms、DMA 速率增益：VoodooHDA 出声不卡（RELEASE-PLAN 之前的音频排查）。
    'sound.maxPeriodSizeMS' = '5'
    'sound.dmaRateGain' = '1024'
}
if ($inst) {
    $vmx['usb_xhci:1.present'] = 'TRUE'
    $vmx['usb_xhci:1.deviceType'] = 'disk'
    $vmx['usb_xhci:1.fileName'] = (Get-RelativeOrFull $inst)
    $vmx['usb_xhci:1.port'] = '1'
    $vmx['usb_xhci:1.parent'] = '-1'
    $vmx['usb_xhci:1.speed'] = '16'
    $vmx['usb_xhci:1.readonly'] = 'TRUE'
}
if ($SerialLog) {
    $vmx['serial0.present'] = 'TRUE'
    $vmx['serial0.fileType'] = 'file'
    $vmx['serial0.fileName'] = 'console.log'
    $vmx['serial0.startConnected'] = 'TRUE'
    $vmx['serial0.tryNoRxLoss'] = 'FALSE'
    $vmx['answer.msg.serial.file.open'] = 'Append'
}
if ($VncPort) {
    $vmx['RemoteDisplay.vnc.enabled'] = 'TRUE'
    $vmx['RemoteDisplay.vnc.port'] = "$VncPort"
    $vmx['RemoteDisplay.vnc.ip'] = '127.0.0.1'
}

$vmxPath = Join-Path $Path "$file.vmx"
# vmx 是 CRLF、不带 BOM 的 UTF-8；值里的双引号与竖线按 vmx 的规矩转义。
$text = ($vmx.GetEnumerator() | ForEach-Object {
    $v = $_.Value -replace '\|', '|7C' -replace '"', '|22'
    "$($_.Key) = `"$v`""
}) -join "`r`n"
Write-Utf8File $vmxPath ($text + "`r`n")
Write-Output $vmxPath
