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

## 之后：新建虚拟机的安装阶段被固件绕过 OpenCore

第 7 步在一台新建的临时虚拟机上做无人值守安装（scripts\install-macos-vm.ps1：恢复环境里抹盘、运行安装盘上的
install-macos.sh，startosinstall 预备完后重启进安装器），前两次都在安装器阶段 panic，且都在同一页：

```
panic(cpu 0 caller ...): pmap_recycle_page: page 0xa0048000 is referenced @pmap.c:1511
System model name: VMware20,1 (440BX Desktop Reference Platform)
```

串口日志里每次开机的内核都报一次可用物理内存的上界，按开机顺序：

| 开机 | 上界 | 说明 |
| --- | --- | --- |
| 恢复环境 | 0x1f7fff000 | 两段 ReservedMemory 生效：经 OpenCore |
| 安装器（startosinstall 后的重启） | 0x23ffff000 | 没有预留，型号 VMware20,1，没有 nub 心跳：没经 OpenCore，随后 panic |

型号 VMware20,1 是 VMware 固件自己的 SMBIOS，不是 OpenCore 填的 iMac20,1。VMware 给 macOS 客体的固件
自己就能引导 APFS；reims-util 生成的 config 里 `Misc > Boot > LauncherOption` 是 `Disabled`，OpenCore
不把自己写进固件的启动顺序。系统盘在 startosinstall 预备完后变得可引导，固件下次开机就直接引导它，
跳过了 USB 上的 OpenCore：没有 ReservedMemory、没有 Reims 的 kext、没有 SMBIOS。OC4VM 的 config 是
`Full`，测试客体 NVRAM 里一直留着它写的启动项，所以以前没暴露。宿主在这期间什么也没写：没有 nub 心跳，
后端从不写客体内存。panic 本身是没有 OpenCore 时 VMware 默认配置下的问题，没再深究。

guest\opencore\vmware.plist 加上 `LauncherOption = Full`（OpenCore 每次开机把自己放到固件启动顺序第一位）
后重做引导盘、清掉虚拟机的 nvram 重装：

| 开机 | 上界 |
| --- | --- |
| 恢复环境 | 0x1f7fff000 |
| 安装器 | 0x1f7fff000 |

装完后的几次开机也都经 OpenCore（0x1f7fff000）。但随后重做引导盘（加启动选单）后的开机又绕过了它
（VMware 日志 `Guest: About to do EFI boot: EFI VMware Virtual SATA Hard Drive (0.0)`）。原因：reims-util
每次做盘都给 GPT 的磁盘与 ESP 新随机 GUID，固件 NVRAM 里 OpenCore 写的 `Boot0005 "OpenCore"` 按设备路径
（含分区 GUID）找盘，重做后找不到，固件就退回启动 SATA 盘。两处一起改：

- reims-util（fork d3fe4fd）：输出文件已是 GPT 镜像（raw、qcow2 或 .vmdk 的 flat 文件）时沿用它的两个 GUID。
- vmx 加 `bios.bootDeviceClasses = "allow:usb"`：固件只从 USB 启动，即总是先进 OpenCore，NVRAM 新建、
  启动项失效都不影响。这个键与它的语法是在 vmware-vmx 26.5.0 里找到的（解析函数 sub_1404501A0，类名表
  0x140BC45A0）：`allow:` 或 `deny:` 后跟逗号分隔的类名 net、usb、pcmcia、cd、hd、fd、efishell、all。
  `efi.bootOrder` 只认 EFI/LEGACY，不能用来排设备。清掉 nvram 后开机：`About to do EFI boot: EFI USB
  Device`，OpenCore 照常从 SATA 启动 Macintosh HD。scripts\new-vm.ps1 的 vmx 模板带上了它。

## 之后：首次开机配置必须装完再放

第一版流程在恢复环境里抹盘后、运行 install-macos.sh 前，把 firstboot.sh 与它的 LaunchDaemon 放进新抹的
数据卷，指望装好的系统首次开机时运行。装完停在设置助理，firstboot.sh 没跑。重做带选单的引导盘进系统的
恢复环境看：数据卷是新的，/Library/LaunchDaemons 里只有安装器自己的
ai.aneesiqbal.ReimsGraphics.stop.plist，根目录多了 "Previous Content"，先放的文件在里面。即 Tahoe 的
安装器遇到已有内容的卷会把原内容挪进 "Previous Content"、新建数据卷。数据卷的名字随安装语言
（"Macintosh HD - 数据"），stage.sh 按 private/var/db/dslocal 找它，不按名字。

流程改成（scripts\install-macos-vm.ps1）：装完等系统第一次开机（串口出现 `found volume … with role = 40
in APFS container`，安装器与恢复环境的开机没有这一行）后断电；重做带选单（不超时）的引导盘，经 VNC 按住
约 300 ms 的方向键与回车选系统的恢复环境（OpenCore 选单轮询键盘，macOS 用的 30 ms 按键收不到；开机时
按住 ⌘R 也进不去，TakeoffDelay 为 0）；终端里运行 stage.sh 放配置后关机；再用不带选单的引导盘开机，由
firstboot.sh 建账户、打开远程登录、装 VoodooHDA，报告 IP 后关机。

## VoodooHDA 的 AuxKC 批准在无人值守下过不去

firstboot.sh 把 VoodooHDA 放进 /Library/Extensions 后 `kmutil load -p` 报
`Extension … not approved to load. Please approve using System Settings.`。排查（临时虚拟机 autoinstall1
与测试客体 tahoe 对照，两者 csr-active-config 都是 0x267 = 0x67 + CSR_ALLOW_UNAPPROVED_KEXTS 0x200）：

- **CSR_ALLOW_UNAPPROVED_KEXTS（0x200）在 Tahoe 不绕过 AuxKC 的用户批准**。tahoe 上 VoodooHDA 能加载是因为
  之前经系统设置"允许"过一次（scripts\guest-kext-approve.py 用 cua-driver 自动点）；autoinstall1 没点过就加载不了。
- 批准状态记在 /var/db/SystemPolicyConfiguration/UAKL.plist（User Approved Kext List）的 UnsignedKernelExtensions
  里，按 kext 的 cdhash。tahoe 的 UAKL 里有 VoodooHDA 的 cdhash，autoinstall1 没有（没批准过就根本没有 UAKL 文件）。
  两机 kext_policy 都是 allowed=1，所以光有 kext_policy 不够。
- 手写 UAKL（填上正确 cdhash、BootSession、结构照抄 tahoe）无效：syspolicyd 有 verifyUAKL/calculateUAKLHash 的
  完整性校验，不认不是它自己写的 UAKL，`kmutil load -p` 仍报未批准。
- 把 VoodooHDA 预先塞进 AuxKC 也没用：kernelmanagerd 开机激活 AuxKC 时逐个重校验，未批准的会被排除
  （日志 `Excluding unapproved kext from boot activation`、`Validate approval … not approved`）。

结论：Tahoe 下未签名/ad-hoc 签名的第三方 kext 进 AuxKC 必须经 syspolicyd 的真实批准动作（系统设置里点"允许"，
或 MDM 策略——但 MDM 的 kernel-extension-policy 按 team id 批准，未签名 kext 没有 team id），没有纯命令行的
无人值守办法。GPU 的 kext（ReimsVmwarePci、Graft、ReimsGraphics、RgfxGate）在 BootKC，经 OpenCore 注入，不受此限；
只有走 AuxKC 的 VoodooHDA（因为依赖 System KC 里的 IOAudioFamily，不能 OC 注入）受影响。
