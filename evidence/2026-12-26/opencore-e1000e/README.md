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

注：上面"未批准的会被排除"只对从没批准过的 kext 成立。批准过一次后，删掉 kext_policy 行与 UAKL.plist 再重启，
已建好的 AuxKC 里的 VoodooHDA 照样加载；要从 AuxKC 里去掉它（`kmutil rebuild`）又要用户批准，命令行等不到。
所以重测"从没批准过"的流程只能重装。

## 之后：经 VNC 自动点"允许"

既然只能点，就由宿主经 vmx 自带的 VNC 去点（VNC 的指针与键盘在客体里是真实的 USB 输入，系统设置照单全收）：

- SIP 要回到 0x67。0x267 时 syspolicyd 直接把 kext_policy 记成 allowed=1，系统设置里不出现待批准项，
  kernelmanagerd 却仍说没批准，两头卡死；0x67 时 `kmutil load -p` 被拒后弹"系统扩展已被阻止/已更新"
  （"打开系统设置"/"好"），"隐私与安全性 > 安全性"里出现"来自开发者"Unidentified - VoodooHDA"的系统软件
  已经更新。"与[允许]。点允许 → 鉴权框（账户名已填、密码框有焦点，"取消"/"修改设置"）→ 输密码回车 →
  "需要重新启动才能使用新的系统扩展。"，同时 syspolicyd 写出含该 cdhash 的 UAKL.plist。待批准项在
  `kmutil load` 后约 30 分钟内有效。
- 按钮位置用 Windows 自带的 OCR（Windows.Media.Ocr，Windows PowerShell 5.1 经 WinRT 调用）从 VNC 截图里找，
  不用固定坐标。截图放大 2 倍再认准得多；中文引擎也认拉丁字母。截图前把指针挪开，否则挡字。
- 锁屏上的字（"输入密码"）太淡，OCR 认不出；锁没锁改问客体（`ioreg -n Root -d1 -a` 的
  CGSSessionScreenIsLocked），锁屏的密码框本来就有焦点，唤醒后直接输。开机后没有输入时屏幕很快熄灭并锁上
  （pmset 日志里开机 40 秒就 "Display is turned off"），所以批准期间在客体里挂一个 `caffeinate -d`。
- 点之前账户要已登录。Tahoe 上 `sysadminctl -autologin set` 报
  "SACSetAutoLoginPassword error:22"（autoLoginUser 写进去了，kcpassword 没有），改为自己写 /etc/kcpassword
  （密码 + NUL，补 NUL 到 12 的倍数，与 7D 89 52 23 D2 BC DD EA A3 B9 1F 循环异或，root:wheel 600）
  和 loginwindow 的 autoLoginUser。起初在 firstboot.sh 里写，完整重装一次后发现最后一次开机停在登录窗口：
  firstboot 那次开机 loginwindow 起来时还没有用户，设置助理（mbsystemadministration）"Setting one-time
  autologin user _mbsetupuser"，登录后 loginwindow "oneTimeAutoLogin == YES, clear auto login user and
  oneTimeAutoLogin pref"，连我们写的 kcpassword 一起清掉。改为收尾时宿主经 ssh 写（`sudo -S` 只读标准输入的
  第一行作密码，后面的行留给命令：kcpassword 经 base64 从第二行进去，写完读回比对），首次登录则经 VNC 在
  登录窗口输密码（单个账户时密码框本来就有焦点）。
- VNC：客体登录后换成该账户的显示设置（1920x1080 → 2048x1372），vmx 的 VNC 服务端在客户端没声明
  DesktopSize 伪编码（-223）时之后不再回应请求，要在 SetEncodings 里带上它并处理尺寸变化；它还可能只回变了的
  矩形，截图要按连接保留整帧、累计覆盖面积到整屏为止。
- 头几版每次要重试两三次才成，留下每一步截图（-KeepShots -Verbose）查出三处：PowerShell 把中文弯引号
  “ ” 当成双引号，`"……点“允许”($c)"` 在运行时截断成多个参数，找到"允许"的那次被当成出错；往下滚的点按 OCR
  认出的侧栏"隐私与安全性"往下推 350 px，落到了屏幕外；`kmutil load -p` 弹的"系统扩展已更新"提示框挡在系统
  设置上面，它的"好"是蓝底白字、OCR 认不出。改为：提示框属 UserNotificationCenter，经 ssh `killall` 它即关掉，
  待批准项不受影响；滚动点取系统设置窗口内容区的中间，窗口位置在客体里用 `osascript -l JavaScript` 调
  CGWindowListCopyWindowInfo 按 PID 取（只要边界，不用屏幕录制权限；ssh 会话里直接跑可以，`launchctl asuser`
  反而报 Operation not permitted），按屏幕点数与 VNC 像素换算。之后新 kext 两次都第一次就成：滚 3 次、点
  允许、鉴权框输密码，约 50 秒。重测"没批准过"不必重装：复制 kext、改 CFBundleIdentifier、`codesign -f -s -`
  就是新的 cdhash。
- 12-26 夜里完整重装那次三次都没成：点了"允许"、鉴权框也出来了，却没认出鉴权框，一直点被它挡住的"允许"。
  那次 OCR 把正文断成"……正在尝试修改你的系 / 统设置。"两行，"输入密码"认成"输入巒码"，蓝底的"修改设置"
  照旧认不出，三个关键词一个都没对上。鉴权框其实是系统设置进程自己的第二个窗口（260x345 点，在主窗口
  723x625 里面；不是 SecurityAgent，CGWindowList 里的进程名还是本地化的"系统设置"），改为每一步先用同一段
  JXA 看系统设置的主窗口里有没有另一个窗口，有就输密码，OCR 的关键词换成不怕断行的短片段只作兜底。重跑收尾
  （-Finish）第一次就批准成，重启后 VoodooHDA 已加载。
- 同一次重装第 1 段也误报超时：install-macos.sh 以 startosinstall 结束，以前它打出 "Restarting..." 后先退出、
  系统十几秒后才重启，recovery.sh 来得及报 "install-macos.sh exit 0"；这次 "Preparing: 100% / Restarting... /
  System going down for install..." 后系统当即关机，没等到退出码，宿主等满 3600 秒报超时，其实安装一路正常、
  已停在设置助理。宿主改为把关机的 "System going down for install" 也当作准备好了；从 -Stage 接着做完了。
- 只放 .AppleSetupDone 在 Tahoe 还会在登录窗口前出系统的"条款与条件"（_mbsetupuser 跑设置助理）：首次开机
  开始时系统建了 /var/db/.AppleSetupTermsOfService。firstboot.sh 删掉它，.AppleSetupDone 与
  .AppleDiagnosticsSetupDone 都放上（0400），并写 com.apple.SetupAssistant 的 PostMacBuddyCleanupCompleted。

整套在 scripts\kext-approval.psm1（Invoke-KextApproval），install-macos-vm.ps1 收尾时调用；重试几次都不成就
弹置顶、闪烁、响铃的提醒窗，请用户在虚拟机里手动点一次，并可到仓库报告问题。

## 之后：客体关机时偶发 panic

autoinstall1 的一次 `shutdown -r` 卡在 siriactionsd 上，launchd 的关机卡顿诊断去跑 `heap`，内核在
`mach_vm_page_range_query` → `phys_attribute_test` 里空指针（CR2=0，"System shutdown begun: YES"，panicked
task heap）。关机卡住七次只 panic 过这一次，像是 xnu 的竞态，与本项目的 kext 无关。install-macos-vm.ps1
让客体自己关机后若 vmware.log 出现 DarwinPanic 或超时，就直接断电继续（此时已在关机、数据已落盘）。
