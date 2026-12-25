# 官方 OpenCore 1.0.8 引导盘：e1000e 网卡下开机内存损坏

RELEASE-PLAN.md OpenCore 计划第 1 步的测试记录：由 `scripts/make-opencore.ps1`（reims-util 生成
config.plist 再合并 `guest/opencore/vmware.plist`）做的引导盘，换到测试客体（Tahoe 26.7.5 25G450、
1 插槽 8 核、8 GiB）上开机。

## 现象

前三次开机都在 30～110 秒内 panic，每次的位置都不同，签名都是内存被写坏：

| 镜像 | kext | boot-args | panic |
| --- | --- | --- | --- |
| oc108 | CI 构建（SDK 27.2） | 上游默认（tlbto_us=0 vti=9 clump_size=16） | APFS `object_in_jhash` 一般保护错误（findmylocateagent 换页） |
| oc108b | 客体当时在跑的 | 上游默认 + `-v serial=1 debug=0x8` | `pmap_remove_range` 一般保护错误，随后嵌套 panic |
| oc108c | 客体当时在跑的 | `keepsyms=1 -lilubetaall -v serial=1 debug=0x8` | `pmap_pv_remove ... pv not on hash`（mds 缺页时，`pmap_enter_options`） |

宿主端这期间一切正常：nub 心跳出现后（"BAR 的 RAM 已预留"）宿主才写客体内存，且只写在两段
ReservedMemory 里（镜像 0x1F8000000 起 126 MiB；BAR 0 页与 BAR 2 在 0x1FFE00000 起 1 GiB + 2 MiB）。

## 原因

新配置不再带 OC4VM 的 `Intel82574L.kext`，于是虚拟机的 e1000e 网卡改由 macOS 自带的 DriverKit
`AppleEthernetE1000` 驱动；三次崩溃的串口日志里都是
`DK: DriverKit_AppleEthernetE1000-... ::start(...) ok`。之前能正常开机的 OC4VM 3.0.1 配置里，网卡由
`Intel82574L` 驱动（`Ethernet [Intel82574L]: Link up on en0`），AppleEthernetE1000 从未加载。

## 验证

引导盘与 config.plist 都不变（oc108c），只把虚拟机的 `ethernet0.virtualDev` 从 `e1000e` 改成 `vmxnet3`：
macOS 自带的 `AppleVmxnet3Ethernet` 接管网卡，MAC 与 IP 不变，开机后长时间运行不再 panic。之后用
CI 的客体包、上游默认 boot-args 做的 oc108d 也正常：Metal 3（GeForce RTX 4060 Laptop GPU）、
SVGA 镜像、iMac20,1 / "8-Core Intel Core i9"，序列号、MLB、ROM、IOPlatformUUID 与换盘前一致，
Apple ID 账户还在。

所以第 1 步不带 Intel82574L.kext，新建的虚拟机用 vmxnet3；上游 boot-args 与崩溃无关，保留。

`softwareupdate -l` 这次没能验证：softwareupdated 取 swscan.apple.com 的 merged sucatalog 时连接被中途断开
（NSURLErrorDomain -1005）或超时（-1001）。宿主上直接 curl 同一个未压缩的目录文件，200 秒只收到 0.9 MB 就超时，
客体那边收到 2 MB 时连接被断开；压缩版（0.5 MB）两边都能下完。是这台机器到 Apple 的网络问题，
与引导盘无关，等网络好时再测。

## 顺带：SIP 与 AuxKC

reims-util 的配置会先删再写 `csr-active-config`，默认是 0（SIP 开启）；OC4VM 的配置不删，客体
NVRAM 里原有的 0x7F 一直留着。SIP 开着的那次开机，系统重建 AuxKC 时把 ad-hoc 签名的 VoodooHDA
去掉了，虚拟机里没有音频设备。make-opencore.ps1 因此默认传 `--disable-sip`（0x67，上游实测的值，
含允许未签名 kext 的 0x1）；换到这种盘后要 `kmutil load -p /Library/Extensions/VoodooHDA.kext`、
重新批准（`scripts/guest-kext-approve.py`）再重启一次，VoodooHDA 才回到 AuxKC。
