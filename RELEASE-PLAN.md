# 发布计划

目标：像上游 reims-ctl 那样，一条命令在 VMware Workstation（Windows 宿主）里装好带 Metal 加速的 macOS，
并能本地一键编译打包、GitHub 上自动编译测试发版。本文是 2026-12-25 的调研结论与分步计划，做完一项勾一项。

## 一、现状（调研结论）

**OpenCore**
- 客体现在用的是 OC4VM 3.0.1 发布包（OpenCore 1.0.7，原版 Lilu 1.7.2），在它上面加了：ReservedMemory（BAR 0 页、
  BAR 2 区域、SVGA 镜像区）、nub 与上游 kext、ProcessorType、boot-args 里的调试项、DataHub BoardProduct。
- 12-14 的 Lilu 卡死：原版 Lilu 1.7.2 读不到 board-id 就无限重试（OC 的早期 DataHub 没有这项）。codex 的修法是
  PlatformInfo > DataHub > BoardProduct（8cc5c07，当时填 VMware 的 "440BX Desktop Reference Platform"；客体现在
  填的是 iMac20,1 的 Mac-CFF7D910A743CAAF，同样有效）。OC4VM 的 d96aa00 与 nextgen 自带 DrDonk 改过的 Lilu 1.7.3，
  读不到 board-id 时回退到 VMM-X86_64，不靠 DataHub 也不卡。
- OC4VM nextgen（9cba177，4.0.0）：OpenCore 仍是 1.0.7；仍带 Lilu、VirtualSMC、RestrictEvents、DebugEnhancer，新增
  CryptexFixup；Cpuid1Data 改成 Ivy Bridge；去掉了 NVRAM Delete 里的 boot-args；新增 VmwareNvram/VmwareTimeout/
  VmwareMouse 三个 UEFI 驱动（经 RPCI 读 vmx 的 guestinfo.oc4vm.*）；vmx 模板加了 sata0.numPorts 2。我们的
  ReservedMemory、kext、ProcessorType、novmm 等它都没有，已有的只有 SATA 两口。
- 上游 reims-util：官方 OpenCore 1.0.8 发布包（钉 SHA256），由 Sample.plist 生成 config；ShowPicker false；
  不放 Lilu（c8cd41a，被 reims-vgpu 自己的 Graft 取代），从没用过 RestrictEvents。隐藏 hv_vmm_present 用两条
  Kernel Patch 互换 hv_vmm_present / hibernatecount 两个 sysctl 名——**在我们的客体上开机 panic**
  （evidence/2026-12-23/apple-id/findings.txt），所以这一招不能照搬。
- 我们自己的 kext 已不依赖 Lilu；Lilu 在客体上只服务于 VirtualSMC、RestrictEvents、DebugEnhancer。

**安装自动化**
- reims-ctl 也没做到无人值守：在线版要在恢复环境点"重新安装 macOS"，离线版要在终端运行
  `sh /Volumes/Installer/install-macos.sh`，设置助理也要人手走完。
- 它的下载做得扎实：BaseSystem 按 chunklist 逐块校验、chunklist 本身验 Apple 的 RSA 签名；InstallAssistant.pkg
  从 sucatalog 取，按 IntegrityData 每 10 MiB 验 SHA-256。
- codex 时期的 scripts/fetch_full.py：按 10 MB 块分给线程池（最多 16 路），块级校验、整包再验、断点续传；但哈希是
  写死的常量，空闲线程不会去拆慢的那块（当时靠多开进程从尾部反向下凑到 24 路），IDM/迅雷因审批和窗口无响应没用上，
  恢复环境里最后仍是用户手敲命令。

**构建**
- 宿主 C/C++（Detours、vmx-launcher、vmx-loader、vmx-shim）是 build.cmd 直接调 cl，每次全编；Detours 只看 lib 在不在。
- 客体 kext 是 Makefile，头文件依赖手写、不全。
- Rust 编译实际用的是 stable 1.100.1，没用上上游钉的 nightly-2026-11-03（脚本在仓库根目录跑 cargo），每次
  `rustup update` 都会全量重编 reims（约 5 GB）。release 档默认不开增量。

**上游兼容性**（reims-vgpu 14 个提交、metal2vulkan 6 个提交逐个审过）
- 可单独提给上游的通用修复（提交号是 12-27 变基到 reims 001c9e074 / m2v c9470c0c7 之后的；已全部提交，见第 9 步）：m2v 双平面测试修正
  （c6230fea0）、m2v object/mesh 内建输入（d099a212d）、reims 区域 slab 用宿主地址（67ed478bc）、reims 拔出时驱动
  正常结束 + 保留进程映射（fddc8bda1 + 5b1a3101f）、reims set_headless_mode（3d12e528d，需带 QEMU 侧用法）、reims
  GPU 名去厂商词（cc1a8aa0f，属行为变更）。
- 留在 fork：邮箱页与 backdoor 一组、region_memory、自旋时长、SERVED_LATE（VMware 专用，上游没有用户，且违反
  "C API 只有 QEMU 一个宿主""不加调优开关"）；C 测试 MSVC 工具链（本机专用）；m2v 独显拉取全部顶点属性（要多卡数据）。
- 12-25 时上游已比我们的基点又走了 reims +668、m2v +229 个提交，提 PR 前要先变基、重测（12-27 已做，见第 9 步）。上游规矩：gitmoji 标题 ≤72 字符；
  动了 guest/ 要连同 guest/prebuilt 与 prebuilt-arm64e 一起提交；m2v 改 src/ 要带 `Conformance:` 行。

## 二、决定

1. **OpenCore**：照 reims-util 的思路，用官方 OpenCore 发布包（钉哈希）自建 VMware 版引导盘，不再依赖 OC4VM 的
   整包；虚拟机类型由 unlocker（[sonyps5201314/unlocker](https://github.com/sonyps5201314/unlocker)，DrDonk/unlocker 的 fork）在 VMware 界面里暴露 macOS。分三步，每步都在客体上验证开机、
   Apple ID、`softwareupdate -l`、Metal 检查后再走下一步：
   1. 官方 OpenCore + ShowPicker false + 我们的 ReservedMemory/kext/ProcessorType；Lilu、VirtualSMC、
      RestrictEvents 暂用 OC4VM nextgen 里 DrDonk 改过的二进制（钉哈希），board-id 由 PlatformInfo Automatic 按
      iMac20,1 填（与原 DataHub BoardProduct 相同）。网卡改用 vmxnet3（macOS 自带驱动），不带 Intel82574L：
      e1000e 交给 macOS 自带的 DriverKit AppleEthernetE1000 时客体内存会被写坏（evidence/2026-12-26/opencore-e1000e）。
   2. 改用 VMware 自己的 SMC（`smc.present = "TRUE"`，unlocker 补的 OSK），去掉 VirtualSMC。
   3. 在 nub 里用 Graft 替换 `kern.hv_vmm_present` 的回答（对 softwareupdated、UpdateBrainService 答 1；对其余进程
      答 0，AssetCache 的内容缓存要的正是 0），去掉 RestrictEvents，最后去掉 Lilu。
2. **第三方参考源码**（open-vm-tools、mesa、linux）：不再由 bootstrap 克隆，README 里给链接。
3. **仓库**：reims-vgpu、metal2vulkan、VoodooHDA 用 gh fork（公开仓库的 fork 只能公开；里面只有上游代码和我们的
   英文提交，以后提 PR 也用它们），父仓库先建私有，发布前做完隐私检查再公开。bootstrap 改从 fork 拉。
4. **免手动安装**：恢复环境里那一步由安装器经 vmx 自带的 VNC（只监听本机、装完关掉）发按键完成。

（以上 1–4 条用户已于 2026-12-25 确认。）

## 三、步骤

- [x] 1. 建仓：父仓库、三个 fork；bootstrap 改从 fork 拉（并钉住验证过的 fork 提交）；参考源码改成链接。（12-26）
- [x] 2. 构建：`VMware-vGPU.slnx`（Detours 静态库、launcher、loader、shim 各一个 vcxproj，共用 props；cargo 用
       Makefile 型工程包起来）；客体 Makefile 加 `-MMD -MP`；Rust 钉上游 nightly、本地开增量、去掉 8 路上限。（12-26：
       全量 105 s、碰一个源文件后 6.6 s、空编 4 s；vmx 占用的产物先挪进 target\inuse\；测试改用 nextest）
- [x] 3. 一键脚本（scripts\build.ps1，12-26）：照 msvcr14x 的做法查环境（vswhere、v145、SDK、rustup、git，缺什么提示安装）、bootstrap、
       devenv.com 编译、打包；只有登记映像劫持、unlocker、核心停放这几步带标记参数以管理员重启自己。（unlocker 归第 7 步）
- [x] 4. CI：windows-2025-vs2026 编宿主并跑测试；xcode-27（Metal bundle 要 macOS 27 SDK，同上游）编 x86_64 kext；
       打 tag 时打包并 `gh release create`。（12-26 跑通：私有仓库的 push 不触发，用 `gh workflow run`；上游三个
       settle 测试假定宿主可用内存够开两个编译进程，16 GB 的 runner 上会超时，ci 配置里跳过）
- [ ] 5. 下载器（Rust）：从 sucatalog 取 InstallAssistant.pkg 与 IntegrityData、从 osrecovery 取 BaseSystem 与签名的
       chunklist；多连接分段下载，空闲连接拆分剩余最多的区段接着下；断点续传；也可列出直链让用户用 IDM/迅雷下到
       指定目录，再按同一份哈希校验。
       进展（12-26）：不另写，直接在 reims-util 的 fork（vmware-port 分支）上加通用功能，以后提 PR：
       `--connections N` 多连接（默认 4，逐 10 MiB 块按 Apple chunklist 的 SHA-256 校验，坏块重取，
       空闲连接偷最长剩余区段的后一半）；`offline-installer --print-urls` 给下载工具的直链，
       `--package FILE` 导入外部下好的 pkg 并逐块校验，任何一块不符即拒；`.vmdk` 输出（monolithicFlat 描述符 +
       `-flat.vmdk`，vmware-vdiskmanager 认）、`offline-installer --vmdk`、`opencore --merge-config`；Windows 上缓存放
       %LOCALAPPDATA%\reims-util。剩：接进一键部署（第 7 步）。
- [x] 6. 引导盘构建器：第二节第 1 条的第 1 步。（12-26：scripts\make-opencore.ps1 + guest\opencore\vmware.plist；
       测试客体换上后开机、Metal 3、SVGA 镜像、身份四项、Apple ID 账户、VoodooHDA 声音都正常；SIP 默认关成 0x67，
       VoodooHDA 才能留在 AuxKC；12-27 起它改由 OpenCore 注入、SIP 缺省开，见第 13 条。`softwareupdate -l` 因本机到 Apple 的网络断流没测成，待补）
- [ ] 7. 建虚拟机与安装：生成 vmx（含声卡、优先级、SATA 两口等已验证的设置）、挂引导盘与安装盘；恢复环境里那一步
       改成自动（候选：安装期间打开 vmx 自带的 VNC，只监听本机，由安装器发按键打开终端运行脚本），装完自动部署 kext、
       建用户、跳过设置助理（待实测可行性）。
       进展（12-26）：scripts\new-vm.ps1（vmx 模板、建盘、挂盘，先检查并按需运行 scripts\unlocker.ps1 解锁 VMware）；
       scripts\install-macos-vm.ps1（`-Version` 由 reims-util 做离线安装盘，`-PrintUrls`/`-Package` 接外部下载工具）
       经 VNC 在恢复环境运行 guest\vmware-setup\recovery.sh 抹盘安装；装完第一次开机后断电，用带选单的引导盘进
       系统的恢复环境运行 stage.sh 放首次开机配置（安装器会把预先放的东西挪进 "Previous Content"），firstboot.sh
       建账户、跳过设置助理、开远程登录、装 VoodooHDA 后关机；收尾卸安装盘、关 VNC 与串口、重做引导盘、ssh 验证。
       途中查明固件两种绕过 OpenCore 的路径（LauncherOption、重做盘换 GUID），用 `LauncherOption = Full`、
       reims-util 沿用 GUID 与 vmx `bios.bootDeviceClasses = "allow:usb"` 堵上（evidence/2026-12-26/opencore-e1000e）。
       VoodooHDA 进 AuxKC 在 Tahoe 必须在系统设置里点"允许"（没有命令行办法），改为收尾时开 VNC、在登录窗口经 VNC
       输密码登录，由 scripts\kext-approval.psm1 经 VNC + Windows OCR 自动点（SIP 要 0x67 才有待批准项；挡在上面的
       "系统扩展已更新"提示框杀 UserNotificationCenter 关掉，滚动点经 CGWindowList 取系统设置窗口，鉴权框也按它
       认——主窗口里的第二个窗口，OCR 会把字认歪；新 kext 实测都第一次就成、约 50 s），重试都不成就弹置顶、闪烁、
       响铃的提醒窗请用户手动批准并可报 issue；之后关机去掉 VNC。（12-27 起 VoodooHDA 由 OpenCore 注入，这套批准已删，
       见第 13 条。）
       `-AutoLogin` 由收尾时经 ssh 写 /etc/kcpassword（首次开机时写会被设置助理 _mbsetupuser 的一次性自动登录清掉）。
- [x] 8. 第二节第 1 条的第 2、3 步：去掉 VirtualSMC、RestrictEvents、Lilu。SMC 用 VMware 自己的
       （`smc.present = "TRUE"`）；`kern.hv_vmm_present` 由 nub 经 Graft 回答（guest/vmware-pci/ReimsVmPresent.cpp：
       处理函数没有符号，改道它调用的 `_cpuid_features`，按返回地址认出那次调用，对上游 rgfx_vm_present.h 名单里的
       两个更新进程保留 hypervisor 位、对其余进程清掉；安装器与恢复环境里不改道）；Lilu 没了插件，连同 `-lilubetaall`
       一起去掉。引导盘里不再有第三方 kext。主测试机实测开机、重启、akd 读到 0、`softwareupdate -l` 有应答、内容缓存
       可开、Metal 3（evidence/2026-12-26/no-lilu）。
- [x] 8a. （12-26 用户报告，发布前必修）VMware 窗口里 macOS 左右有黑边。分辨率本来就跟随控制台视图
       （console.rs），黑边来自库把宽度向下取到 16 的倍数（视图 2059 → 模式 2048，VMware 居中，两边各 5 px）。
       这一取整只为统一内存设备上就地绘制客体表面；独显上表面本来就是拷贝。改为：我方钩子 set_headless_mode 只在
       就地绘制的设备上取 16，否则宽高都只取偶数（reims-vgpu bdf1c99f3；之前的提交号是 5fb144e57、e582ab8ce）；视图是奇数时宿主 svga.rs 把帧补一列 / 一行
       （重复最后一列 / 一行）到视图大小再发布，VMware 屏幕定义成和视图一样大。实测 2059x1372 视图：模式 2058x1372、
       SVGA 屏幕 2059x1372，视图第 0 到 2058 列都是桌面（evidence/2026-12-26/black-bars）。核显（统一内存）宿主上仍按
       16 取整，最多留 15 列黑边，换来就地绘制省下的每帧 2.5–3.9 ms GPU（上游在 Iris Xe 上量的）。
- [x] 9. 变基到上游最新、重测；按"小而通用先提"的顺序提 PR。
       12-27 变基完成：reims 001c9e074、m2v c9470c0c7、reims-util 03cc8f5，三个 fork 已推，宿主、客体、m2v 的测试都已归因
       （evidence/2026-12-27/upstream-sync/master-001c9e0.txt）。
       变基后发现回归并已修：上游让 Windows 宿主不再提供 IMPORT_ADDRESSES_LATER，我方区域 slab 只在 LATER 时用宿主
       地址，于是没有 pool 时 Shared 缓冲的 gpuAddress 一读就挂 GPU、设备丢失；改为有 asker 就问宿主地址（67ed478bc，
       vmware-port-master 5fb144e57），主测试机 metal_gpu_address 九种全 0 错（同一 evidence 第五节）。以后每次变基
       后都在主测试机跑一遍 metal_gpu_address。
       已提 PR（12-27）：steelbrain/metal2vulkan#146（双平面测试修正）、#147（object/mesh 内建输入）；
       steelbrain/reims-vgpu#375（GPU 名去厂商词）、#376（拔出时驱动正常结束 + 保留进程映射）、#377（区域 slab 用宿主地址，c95c94d3c，基于上游 master cb1d6f497）。
       12-27 上游已合并 #146（ee9c47bfd）、#147（6e71539b9）、#375（04cd27665），#376（e4f4d9648）、#377（64f64f957）随后也合并，五个都没有评论。
       下次变基时这五个提交应被上游的同一改动吸收（变基后核对 fork 分支上不再有重复的提交）。
       set_headless_mode 要带 QEMU 侧用法，暂留 fork。
       12-27 最后一次变基（reims ce1b4486c、m2v a5c16bbef）后，五个 PR 的提交都按上游的去掉；其中 #375 上游以
       -s ours 合并、改动没进上游，按用户的偏好在 fork 上补回，见第 13 步。此后与上游同步只 merge。
- [x] 10. 发布页 README（含捐赠二维码）、宿主核心停放等注意事项；公开前做一次隐私检查（evidence 里的路径、标识）。
       （12-27）README.md（英文）+ README.zh-CN.md，LICENSE 与上游相同（GPL-2.0-or-later OR LGPL-3.0-or-later）。
       隐私检查扫了所有分支的全部 blob 与提交说明（artifacts/tmp/privacy-scan.py，身份值运行时从 vmx、客体
       ioreg、identity.json 读、只打码输出）：唯一真问题是 evidence/2026-12-24/in-process-transport/ 下 3 份
       vmware.log 原样副本（一套旧客体身份、宿主机名、虚拟机 UUID、MAC、Windows 用户目录），已用 filter-branch
       从 3997c56 起的 21 个提交里删掉（新旧号对照 artifacts/tmp/purge-map.txt，改写前的本地备份分支
       local-only/before-purge 不推送）。截图里的“关于本机”序列号一栏为空或已打码。
       （12-27 用户要求）README 中英双语可切换、默认英文：README.md 为英文（仓库首页默认显示），README.zh-CN.md
       为中文，两份顶部互链「English | 简体中文」，内容逐节对应，改一份必须同步另一份。
- [x] 11. （12-27 用户要求）公开与发版：默认分支改为 main——旧 main（Codex 时期的提交）先改名归档为英文名
       （意为"Codex 未完成、最终偏离方向的尝试"），新 main 取 reims-upstream-port；以后仍在 reims-upstream-port
       开发，功能做完再推 main。隐私检查覆盖所有分支与全部历史（公开后每个分支的历史都看得到）。公开后打 tag，
       由 CI 编出 release 包（先出草稿），下载这个包从零装一台测好再发布。
       用户 12-27 补充：GitHub 上不留旧私有仓库作备份（占坑位）。做法：用原名新建公开仓库，只推 main、
       reims-upstream-port 与归档的旧 main；旧仓库删掉（本地有全部分支与改写前的历史）。
       （12-27 完成）公开仓库 sonyps5201314/VMware-vGPU 只有三个分支：main（缺省）、reims-upstream-port、
       archive/codex-unfinished-diverged-attempt；旧私有仓库已删。新仓库上 push 不触发 CI（原因未明），要用
       `gh workflow run ci.yml --ref <分支或标签>` 手动跑。v0.1.0（a89c954）由 CI run 51997406774 编出草稿，下载
       后校验全过；从零无人值守装出一台 macOS 26.7.3（约 25 分钟，不用点），Metal 3、声音、自动登录正常，
       metal_check / gl_check / mps_check / metal_gpu_address 全对，随后公开
       （evidence/2026-12-27/release-v0.1.0/发布包测试.txt）。
- [x] 12. （12-27 用户要求，发版后做）显卡切换：让 CPU 核显也能用于加速，界面优先放开始菜单；能即时生效最好，
       不能就先做重启后生效。
       调研（12-27）：上游库按 `MESA_VK_DEVICE_SELECT` 等变量（`vendor:device`）挑 GPU，每次建 rt 设备都重读，
       没有缓存（reims-vgpu-vulkan device_choice.rs）；后端每次客体启动建一台设备、客体重启时释放（serve.rs），
       最后一台释放后 rt 设备也放掉。所以**重启 macOS 即可换卡，不必关虚拟机电源，上游不用改**。即时生效做不到：
       客体的 Metal 对象都在 rt 设备上，换卡等于设备拔出再插入，而 macOS 的 WindowServer 运行中来了 GPU 会断言退出。
       宿主是 NVIDIA 10de:28e0 + Intel 核显 8086:a788（Vulkan 名 RaptorLake-S Mobile Graphics Controller）。
       可行性：指定 8086:a788 跑上游三个 rt 测试（含 gpu_check 自检：纹理、绘制、显示各项）全过，日志写明 GPU 是
       0x8086（12-27）。核显是统一内存，上游就地绘制客体表面（`shapes_in_place`），模式宽向下取 16 的倍数，最多比
       视图窄 15 列。**不补列**：补出的列 VMware 也当客体屏幕，按发布的宽度换算绝对指针坐标，客体却按真实宽度，
       差 15 列时屏幕右侧点击会偏十几像素（菜单栏右边的图标会点错）；差 1 列（独显）时误差 1 像素才补。核显上
       照旧居中，两边各最多约 7 像素黑边，写进 README。
       设计：选择存 HKCU\Software\VMware-vGPU 的 Gpu（空或 auto = 库的缺省、先独显；否则 vendor:device）；后端每次
       建设备前读它、设或清本进程的 MESA_VK_DEVICE_SELECT（用户自己环境里设了且选 auto 时不动），并把本次用的选择
       记到 HKCU\Software\VMware-vGPU\Running 下（vmx 路径 → pid|选择），退出时删；开始菜单的「VMware-vGPU 显卡
       切换」（host/gpu-select，C++ Win32，MSVC）用 Vulkan 列出 1.2 以上的 GPU 供选择，写 HKCU，列出在跑的 macOS
       虚拟机、标出要重启 macOS 才生效的；register.ps1 建 / -Off 删开始菜单快捷方式，打包与 CI 带上它。
       进度（12-27）：后端 gpu.rs（解析、读 HKCU、设 / 恢复变量、易失 Running 记录，单元测试 3 个）接进 serve.rs；
       host/gpu-select（每显示器 DPI v2、中英按界面语言、单实例、`--list` / `--set` 命令行）在本机列出 Intel 与
       NVIDIA 两块、「自动」落到 NVIDIA，点选核显并应用后注册表为 8086:a788；register.ps1 建开始菜单快捷方式（图标
       用 setupapi.dll 的「显示适配器」），build.ps1 打包它，README 中英加「切换显卡」一节。顺手修了 vmx 开着时
       构建失败：新版 cargo 的产物在 build\<包>\<哈希>\out\，release\ 下是硬链接，两个 vcxproj 的 InUseCandidate
       补上这一处（以前要手动改名）。另：上游许可证在包里改放 third-party-licenses\（原来的 licenses\ 在 Windows
       上与本项目的 LICENSES\ 合成了一个目录，v0.1.0 包里如此）。
       主测试机实测（12-27，evidence/2026-12-27/gpu-select/显卡切换.txt）：选核显开机，客体 Chipset Model 为
       RaptorLake-S Mobile Graphics Controller、Metal 3、2048x1372，metal_check / gl_check / mps_check 全对；界面列出
       在跑的虚拟机及其用的卡，改选自动后标出「重启 macOS 后换成 NVIDIA」；只重启 macOS（vmx 不动）即回到 NVIDIA。
       核显上的已知问题：metal_gpu_address 的 managed 一例读到 NaN（NVIDIA 上对；12-29 查明是没有 Shared pool 的宿主才有的
       问题，已修，见第 16 条）；上游
       on_vulkan_a_managed_texture_lies_over_its_cpu_copy_only_where_in_place 在 Intel 的 Windows 驱动上 "none in
       place"（全走两份拷贝，数据对）。
       自查后修（404ebb3）：RegCreateKeyEx 带易失选项时，路上缺的中间键也会建成易失的。用户从没打开过切换界面就
       开虚拟机时，HKCU\Software\VMware-vGPU 会被建成易失的，之后存的 Gpu 选择注销后就丢。改为父键按持久建、只有
       Running 是易失的，退出时只打开不新建。加了单元测试，改回旧写法时它会失败。
       v0.2.0 已公开（12-27）：标签 v0.2.0 = cf25a07，CI run 52011588534 出包；下载后在 v0.1.0 装出的虚拟机上测了
       显卡切换（自动 → 核显 → 自动，都只重启 macOS）和 register.ps1 -Off 再公开（evidence/2026-12-27/release-v0.2.0）。
       客体 kext 与 v0.1.0 逐字节相同，旧虚拟机不用重做 OpenCore 盘。README 加了 VMware 窗口里跑 macOS 的截图。
- [x] 13. （12-27 用户要求）v0.2.0 之后的一批，做完最后一次变基到上游，之后只 merge 不改写历史：
       - 更新（fabf3ed）：开 macOS 虚拟机时后台检查新版本，三档策略（提示、自动、不检查，缺省提示），开始菜单
         「VMware-vGPU 更新」。
       - 安装程序（67686a9）：vgpu-setup.exe 一个程序管安装向导、设置窗口与命令行。界面只收集选择、显示进度，
         真正的工作交给它自己的命令行（以管理员身份再起自己，经日志文件逐行取回输出、警告与错误），两种入口走同一套
         代码。zip 绿色版保留；包里的脚本改到 Windows 自带的 PowerShell 5.1 能跑，用户不用装 PowerShell 7。
       - 新建虚拟机向导（host/new-vm，new-macos-vm.exe）：独立向导，不改 VMware 的简易安装。安装盘来源（从 Apple
         下载、下载工具下好的 pkg、已有的离线安装盘、接着装）、名称与位置、内存、核数、磁盘、语言、账户与自动登录，
         覆盖 install-macos-vm.ps1 的参数；后台跑该脚本，按 "##vgpu stage/percent/error" 显示进度。「停止」时把正在
         装的虚拟机断电，不杀启动器（它的 Job 是 kill-on-close，杀它就连 vmx 一起杀了）。从 PowerShell 7 里起的
         向导要给子进程去掉 PSModulePath，否则 5.1 加载 7 的模块失败（启动器起 refresh-bootdisk 也一样）。
       - VMware 向导提醒（new-macos-vm.exe --watch，登录后常驻，安装时可选）：VMware 的「新建虚拟机向导」认出
         macOS 安装镜像时，提示那样建的虚拟机没有显卡加速，可改用我们的向导；「不再提醒」记在 HKCU。
       - 声卡驱动改由 OpenCore 注入（用户指出 VoodooHDA 的 README 说支持 OpenCore）：fork 的 vmware-port 原先基于
         Release368（3.6.7），依赖系统的 IOAudioFamily，只能进 AuxKC、要批准。上游 main（3.7.x）有给引导器的编法，
         把 Apple 的 IOAudioFamily 740.1 编进 kext，只依赖 IOPCIFamily 与 KPI。fork 合并上游 main（e7eb2b4，merge
         不改写历史），guest/voodoohda/Makefile 改按这种编法编（3.7.2），make-opencore 把它加进 Kernel > Add。于是
         删掉 kext-approval.psm1、ocr.ps1、guest-kext-approve.py 与收尾时的 VNC 登录；SIP 缺省改为开（-KeepSip
         换成 -DisableSip）。IOAudioFamily 是 APSL 1.1：kext 的 NSHumanReadableCopyright、包里的 guest\licenses 与
         README 都写明源代码在 fork 的 tranc/IOAudioFamily。
         实测（12-27，evidence/2026-12-27/voodoohda-bl）：autoinstall1（v0.2.0 装的，AuxKC 里有 3.6.8）换新引导盘后
         SIP 开，VoodooHDA 3.7.2 从 BootKC 载入，AuxKC 那份没载入；5 个音频设备，afplay 出声，Metal 3。用新向导从零
         装 wizard1（已有离线安装盘）20 分钟装完、不用点：SIP 开着首次开机建账户、开远程登录都正常，收尾后 Metal 3、
         VoodooHDA 3.7.2、有声音、自动登录。
       - README 改成安装程序优先，绿色版与命令行折叠；各选项的说明放在安装界面里。
       - 最后一次变基（12-27，evidence/2026-12-27/upstream-sync/master-ce1b448.txt）：reims-vgpu 变基到上游 master
         ce1b4486c（5e142b414，我方 15 → 12 个提交，#376、#377 已进上游），metal2vulkan 变基到 a5c16bbef（da9fcafd3，
         6 → 4 个，#146、#147 已进上游），reims-util 上游没变。#375（GPU 名去厂商词）上游以 -s ours 合并、改动没进
         上游（上游的规矩是 x86-64 客体的显卡名带 "AMD - "），变基时 git 把它当作已应用跳过，"关于本机"一度变回
         "AMD - <显卡名>"；按用户的偏好在 fork 末尾补回（5e142b414）。宿主、客体、metal2vulkan 的测试都归因过，
         主测试机 metal_gpu_address 九种全 0 错。发布版锁定的旧 head 留在两个 fork 的
         tag vmware-vgpu-v0.1.0、vmware-vgpu-v0.2.0 上。此后 fork 分支只 merge，不再强推。
       - 发布测试里加的两处修复：更新检查在 API 被限流（未登录每小时 60 次，回 403）时改经发布页的跳转取最新版本
         （dcc79b4）；reims-util 并行下载在连接中途断开时留下已收到的部分、块内接着下（fork 3c87304，锁定于 107a92b），
         之前 Apple 国内节点每个响应 1 MB 以内就断时，10 MiB 的块永远凑不齐、下载停在 0%。
       v0.3.0 已公开（12-27，用户授权测好后自行发布）：标签 v0.3.0 = 107a92b，CI run 52073380867 出包；测了覆盖与同版本
       安装、向导从零装一台（20 分钟）、v0.2.0 装的虚拟机开机时重做引导盘、经代理从 Apple 下载与停止后续传、提醒、更新到
       测试版本、两种卸载（evidence/2026-12-27/release-v0.3.0/发布包测试.txt，末尾有几条不影响本版的待办）。
- [x] 14. （用户要求）v0.3.1：下载与 v0.3.0 测试记下的后续问题。
       - reims-util（fork，锁到 45d49dd）：一个地址断开后，后面的连接先去 DNS 给的别的地址，绕开只送 1 MiB 甚至 0 字节的
         坏节点；没设 HTTPS_PROXY 时用 Windows 设置里的代理。多连接与换节点提给了上游（steelbrain/reims-util#8、#9），
         声卡修复提给了 CloverHackyColor/VoodooHDA#38。
       - 向导：默认 8 个连接（2c8b4c7）；下载阶段停止不再说「虚拟机已关机」；空间检查扣掉已下的部分；停在完成页时再打开
         回到第 1 页；从安装目录直接卸载不再把自己算作「正被占用」（5b07840）。
       - 发布测试里修的：VMware 窗口全关时 vmrun start gui 起的 vmware.exe 继承并占住输出管道，Invoke-Native 等管道关闭，
         安装停在「开机，从安装盘进恢复环境」；改为读到程序退出为止（d28f9f4）。
       v0.3.1 已公开（12-28）：标签 v0.3.1 = d28f9f4，CI run 52262402625 出包；测了覆盖与同版本安装、VMware 窗口关着时向导
       完整装一台（22 分钟）、从 Apple 下载（直连、系统代理、停止、续传、8 个连接）、空间检查、重开向导
       （evidence/2026-12-28/release-v0.3.1/发布包测试.txt）。之后 CI 提速（8290091）：Reims 只编一遍、单元测试另起作业
       并行、C++ 开 /MP，Windows 打包作业 21.4 → 11.5 分钟。
- [x] 15. （用户要求）v0.3.2：向导装好 VMware Tools。
       - 取 darwin.iso 里的 Tools 12.1.1，SIP 开着装：vmhgfs 由 OpenCore 注入、/etc/pam.d/vmtoolsd 在恢复环境写入、
         不装 VMwareGfx（4ba8c53）；收尾等 Tools 最多 5 分钟（e2d6c5f）；安装盘目录在系统盘上时多留 10 GB，README 写明
         第一次用共享文件夹要点「允许」（1c947f3）。CI 提速：Reims 单独一个作业、Rust 缓存第三方依赖（2508542）。
       v0.3.2 已公开（12-29）：标签 v0.3.2 = 1c947f3。CI 的 macOS 作业三次都排不上机器，按 release 作业步骤本地组装
       （宿主包 run 52398296215、客体包 run 52352098590 即 4ba8c53）；测了覆盖安装、向导再装一台（21 分钟）、空间提醒
       （evidence/2026-12-29/release-v0.3.2/发布包测试.txt）。
- [x] 16. v0.3.3（12-29 用户要求：同步所有上游、修好核显的 managed 一例、重测后发布）：
       - 同步上游（evidence/2026-12-29/upstream-sync/master-b61e06a.txt）：reims-vgpu b61e06a02、metal2vulkan 8c7990d63、
         reims-util 09b5153（我方 #8 到 #15 都已合并）。客体 kext 有变化。
       - 核显上 Managed 缓冲区经 gpuAddress 读到错的数据：上游没修，已在 fork 修好（reims-vgpu 6020540e4），九种全对。
         原因是宿主只在有 Shared pool 时才告诉客体 Managed 缓冲区就在 CPU 副本的地址上，而 VMware 给不了 pool。
       - 核显上 VMware 控制台两边不再留最多 15 列黑边（reims-vgpu 4c83bcd4c）。实测 VMware/Windows 的 Intel 核显上
         没有表面能就地绘制，16 像素步长换不到性能，去掉无损（evidence/2026-12-29/igpu-width/核显黑边.txt）。
       - 国内下载恢复镜像会整个失败，测向导时碰到，v0.3.2 也一样：Apple 把 oscdn.apple.com 轮流指向金山云和 Qtlcdn，
         DNS 缓存 1 到 10 分钟，而金山云的节点都送不完这个文件。有两个节点断流就改去 Qtlcdn，再不行去 Akamai
         （reims-util 1209d7d；evidence/2026-12-29/release-v0.3.3/下载节点.txt）。
       - 向导设的自动登录只管用一次，发布测试里重启新虚拟机时发现，v0.3.2 也一样：设置助理留下的一次性标记
         oneTimeAutoLogin 让 loginwindow 登录一次后把设置清掉。写的时候删掉标记，装完再核对设置还在不在。已经装好的
         虚拟机要在系统设置里再打开一次（要账户密码，更新时没法代办）
         （evidence/2026-12-29/release-v0.3.3/自动登录.txt）。
       v0.3.3 已公开（12-29）：标签 v0.3.3 = 66403be，CI run 52539835999 出包（第一次打在 12413af，测出自动登录的问题后删掉
       重打）；测了覆盖 v0.3.2、向导从 Apple 下载装一台（31 分钟）和用做好的安装盘再装一台（24 分钟）、两块显卡、v0.3.2 的
       绿色版经程序内更新升上来（evidence/2026-12-29/release-v0.3.3/发布包测试.txt）。
- [x] 17. v0.4.0（12-30 公开，标签 71604bb，用户要求：时区、高刷新率、同步上游、索引进显存；测好后自行发布）：
       - 同步上游（evidence/2026-12-30/upstream-sync/master-a6a2788.txt）：reims-vgpu a6a2788b2、metal2vulkan cc13f0f9f。
         客体 kext 只有 RgfxGate 变了。
       - 显示器的刷新率跟随 VMware 窗口所在的屏幕，60 到 120 Hz；VMware 窗口自己约 96 帧/秒封顶，所以不给更高
         （evidence/2026-12-30/refresh-rate）。
       - 独显上多次绘制共用的 Shared 索引改从显存里读：Chrome 的 Aquarium 两万条 53～67 → 67～78 帧/秒，GPU 占用 74～85% →
         36～38%；Safari 用 Managed 索引，没有变化（evidence/2026-12-30/index-copies）。与上游"Metal 不会拷的就不拷"的规则
         冲突，提了 steelbrain/metal2vulkan#159 请上游决定，不收就留在 fork。（同日下午撤掉并关了 #159，原因见第 18 条。）
       - 向导把新虚拟机的时区设成和宿主一样（evidence/2026-12-30/time-zone）。
       - CI 的 macOS 作业三次排不上机器，照 v0.3.2 的办法本地组装；两块显卡、新装一台都测过
         （evidence/2026-12-30/release-v0.4.0）。
- [x] 18. v0.4.1（12-30 公开，标签 51dc0e8，用户定：要做的不多了、以后维护会变慢，现在发）：
       - 客体的 bundle 重新认出 Chrome 152 起的 ANGLE（Chrome、Edge、新的 Electron），静态网格的顶点和索引都从显存画。
         RTX 4060 上和 v0.4.0 比：104 MB 静态网格每帧 GPU 14.4 → 2.1 ms，占用 100% → 31%，功耗 22 → 10 W；Aquarium 三万条持平（55.5 与 53.9 帧/秒，两次开机之间的差别更大），那里 v0.4.0 的索引拷贝已经起作用
         （evidence/2026-12-30/chrome-angle；steelbrain/reims-vgpu#431 同日合进上游）。有了它，那份索引拷贝在 Chrome 里没有
         额外好处，已从 fork 撤掉。
       - VMware 换了构建（升级）后，有 NVIDIA 显卡的宿主上虚拟机不再一建显卡设备就崩：vmx 的时钟包装改从系统函数入口上的
         跳转去找，不靠写死的地址；其余快路径在不认识的构建上停用、退回轮询，慢得不多。维护变慢以后这一条最要紧
         （evidence/2026-12-30/unknown-vmx-build）。
       - 同步上游（evidence/2026-12-30/upstream-sync/master-1893b46.txt）：reims-vgpu 1893b4619、metal2vulkan ad56a5445。
         客体 kext 只有 RgfxGate 变了。
       - CI run 52732804716 自己出包（这次 macOS 作业排上了机器）；覆盖安装、两块显卡、不认识的 VMware 构建都用这个包测过
         （evidence/2026-12-30/release-v0.4.1）。
- [x] 19. v0.4.2（12-31 公开，用户要求）：
       - 启动 macOS 虚拟机时 VMware 没解锁（升级、重装之后），先问用户要不要解锁；同意就关掉 VMware 的窗口、解锁、再启动这台
         虚拟机，不同意就照常启动（evidence/2026-12-31/unlock-prompt）。用没解锁的原版 VMware 真跑过，包括开着 UAC 的普通
         账户；从中修了五处：解锁撞上还被占用的文件而失败、失败后 VMware 的服务没开回来、多下载 126 MB、窗口里启动的虚拟机
         解锁后跑到后台、很晚才点不解锁会留下没人管的 vmware-vmx。
       - 更新程序并进「VMware-vGPU 设置」，开始菜单从四项减到三项（evidence/2026-12-31/one-settings-program）。
       - 同步上游（evidence/2026-12-31/upstream-sync/master-80f07ab.txt）：reims-vgpu 80f07abc2、metal2vulkan 0cc00d61a、
         reims-util 18fa104（我方的 #16 已合进去）。客体 kext 只有 RgfxGate 变了。
       - CI run 52905708863 自己出包；覆盖安装、没解锁的 VMware、两块显卡都用这个包测过（evidence/2026-12-31/release-v0.4.2）。
- [ ] 20. 以后（没定版本）：
       - 客体关机时偶发内核 panic（pmap_recycle_page @pmap.c:1511）已查明：是 macOS 26 内核在 x86 上的 pmap 竞争
         （只读页并发缺页撞上写时复制断链，留下孤立 PV 登记，释放时 pmap_recycle_page 发现页还被登记就 panic），与本
         项目无关——用只走 POSIX 的普通用户态程序即可复现、签名与真实关机逐帧一致，panic 路径也不经我们的页链钩子；
         并在一个一个 kext 都不加、不预留内存、宿主后端也不起的纯净客体上连复现 8 次、逐帧一致，彻底排除我方。
         不需为此出修正版，碰到再关一次即可。复现程序、只读核对工具与完整论证见 evidence/2026-12-30/shutdown-panic。
       - metal2vulkan 新的「接着画」（编码器之间隔着小拷贝时不结束渲染）在独显上只起一部分作用：我方在那里拉取全部顶点
         属性，往同一个顶点缓冲区别处拷贝仍要结束渲染。做法与前提见 master-b61e06a.txt 第六节。
