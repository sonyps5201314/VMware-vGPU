# VMware-vGPU

[English](README.md) | **简体中文**

让 Windows 上 VMware Workstation 里的 Intel 版 macOS 客体用上 Metal 加速：虚拟机里的 macOS 用你电脑自己的显卡绘制，
桌面、应用和游戏都有硬件加速。

VMware-vGPU 把 [Reims vGPU](https://github.com/steelbrain/reims-vgpu)（上游在 QEMU 里运行的 macOS 虚拟显卡）移植到
VMware Workstation。Reims 的客体驱动、Metal 插件和把 Metal 调用放到 Vulkan 上执行的宿主库都原样使用，只把和 QEMU
绑定的那一层（PCI 设备的寄存器、共享内存和中断）换成能在 VMware 里工作的实现。

![VMware Workstation 窗口里的 macOS Tahoe：Chrome 跑 WebGL Aquarium 两万条鱼，60 帧/秒；“关于本机”显示 GeForce RTX 4060 Laptop GPU](docs/images/macos-tahoe-in-vmware.webp)

*VMware Workstation 26.5 窗口里的 macOS Tahoe 26.7，用宿主的 GeForce RTX 4060 Laptop GPU 绘制：Chrome 里的
[WebGL Aquarium](https://webglsamples.org/aquarium/aquarium.html) 跑两万条鱼，60 帧/秒。*

## 现状

在一台机器上测试：Windows 11 Pro 23H2、NVIDIA GeForce RTX 4060 Laptop GPU（驱动 581.57）、VMware Workstation 26.5.0、
Intel 版 macOS Tahoe 26.7。

- macOS 的默认 Metal 设备就是宿主的显卡（Metal 3），WindowServer 在它上面合成整个桌面。
- VMware 窗口直接显示加速后的桌面，分辨率跟随窗口大小。刷新率跟随窗口所在的屏幕，最高 120 Hz；240 Hz 的屏幕上实测
  约 95 帧/秒，这是 VMware 窗口自己的上限。
- Metal、SceneKit、Core Animation 应用、Blender，以及 Safari 的 WebGL 和 WebGPU 都正确绘制。
- 经 VMware 的 HD Audio 出声、Apple ID 登录、软件更新都可用。
- 有两块显卡的电脑上，开始菜单的“显卡切换”让 macOS 重启后换用另一块：除 NVIDIA 独显外，CPU 的 Intel 核显
  （Core i9-13900HX）也测过。
- 向导建好虚拟机、从 Apple 下载 macOS、安装并建好账户，中途不用点。它也装好 VMware Tools：复制粘贴、拖放、
  共享文件夹与 `vmrun` 的客体操作都和 Windows、Linux 虚拟机一样能用。

上游 Reims 仍是测试版，应用跑得怎样还取决于你的显卡和驱动。其他显卡、宿主和 macOS 版本没有测过。

## 要求

- 64 位 Windows 11。Windows 10 没有测过。
- VMware Workstation Pro，测试用的是 26.5.0。VMware-vGPU 会用 [unlocker](https://github.com/sonyps5201314/unlocker)
  在其中解锁 macOS 客体。换成 VMware-vGPU 还不认识的 VMware 构建（比如以后升级了）时，图形改走一条稍慢的路，用 26.5.0
  自带的统计版试过。
- Reims 支持其 Vulkan 驱动的显卡。有两块显卡的电脑默认用独立显卡，也可以[换成另一块](#切换显卡)。
- 约 60 GB 空闲磁盘空间给虚拟机（虚拟磁盘最大可涨到 128 GB），另约 20 GB 给它做的安装盘镜像。
- 16 GB 或更多内存：虚拟机占 8 GB。

## 开始使用

1. 关掉 VMware Workstation 和其中的虚拟机，好在 VMware 里解锁 macOS 客体。
2. 从 [Releases](https://github.com/sonyps5201314/VMware-vGPU/releases) 下载 `VMware-vGPU-<版本>-setup.exe` 并运行。
   安装程序没有签名，Windows 可能提示“已保护你的电脑”：点“更多信息”，再点“仍要运行”。安装程序里每个选项都写明了
   作用，Windows 会请求一次管理员权限。
3. 在安装程序最后一页保持勾选“现在新建一台 macOS 虚拟机”；以后从开始菜单打开 **VMware-vGPU 新建 macOS 虚拟机**
   也是同一个向导。选好 macOS 从哪儿来（从 Apple 下载、下载工具下好的 `InstallAssistant.pkg`，或已有的离线安装盘）、
   虚拟机的名称和位置、要建的账户，之后向导自己往下做：下载 macOS（每块都按 Apple 的哈希校验）、建虚拟机、安装
   macOS、建账户、跳过设置助理，并把时区设成和 Windows 一样。在测试机上，macOS 下好之后整个过程约半小时。
4. 以后在 VMware Workstation 里照常打开并启动这台虚拟机即可。

用 VMware 自带的“新建虚拟机向导”建的虚拟机没有显卡加速。那个向导认出 macOS 的安装镜像时，VMware-vGPU 会提示你
改用它的向导。

macOS 虚拟机启动时，VMware-vGPU 在后台检查新版本；除非你在安装程序里另选了，有新版本时它先问你再安装。开始菜单的
**VMware-vGPU 设置** 也能检查更新，还能改安装时做的选择、卸载。

<details>
<summary>不用安装程序：绿色版与命令行</summary>

`VMware-vGPU-<版本>-windows-x64.zip` 里的文件与安装程序里的相同。

1. 用 `SHA256SUMS` 核对。右键点它，选“属性”，勾选“解除锁定”后点“确定”，再解压到一个会一直保留的目录，例如
   `C:\VMware-vGPU`。
2. 运行该目录里的 `vgpu-setup.exe`，它打开“VMware-vGPU 设置”：点“登记”，让 macOS 虚拟机经这个目录里的启动器
   启动；它说 VMware 没解锁时再点“解锁 VMware”。挪了目录要在新位置再登记一次。
3. 用目录里的 `new-macos-vm.exe` 建虚拟机，就是上面那个向导。

`vgpu-setup.exe` 在命令行里也能做这些，要管理员权限的命令经 UAC 请求一次。它是窗口程序，在 PowerShell 里要在后面加
`| Out-Host` 才会等它结束（cmd 里用 `start /wait`）：

```powershell
.\vgpu-setup.exe --register --shortcuts --watcher --unpark | Out-Host  # 登记本目录：开始菜单、提醒、核心停放
.\vgpu-setup.exe --status | Out-Host                                   # 版本、登记、VMware 与核心停放的状态
.\vgpu-setup.exe --help | Out-Host                                     # 全部命令，例如 --update、--unlock、--unregister
.\VMware-vGPU-<版本>-setup.exe --install --policy prompt | Out-Host    # 不经向导直接安装
```

向导运行的是 `scripts\install-macos-vm.ps1`，它也能在 Windows 自带的 Windows PowerShell 5.1 里单独运行：

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\install-macos-vm.ps1 -Path D:\VMs\macOS -Version 26 -UserName alice -AutoLogin
```

它先问账户的密码，之后做的事与向导相同。`-PrintUrls` 列出 Apple 的直链给下载工具用，`-Package <InstallAssistant.pkg>`
导入下好的文件，`-Installer <镜像>` 直接用已有的离线安装盘。脚本开头的注释说明了每个选项，例如 `-Language`、
`-MemoryMB`、`-Cores`、`-DiskGB`。账户名和密码只能用 ASCII 字符。

</details>

## 切换显卡

有不止一块 GPU 的电脑（比如 CPU 带 Intel 核显、另有 NVIDIA 独显的笔记本）上，macOS 默认用独显。要换一块，从开始菜单
打开 **VMware-vGPU 显卡切换**，选好显卡后点“应用”。选择在 macOS 下次启动时生效：重启 macOS（苹果菜单 > 重新启动）
即可，不必关闭虚拟机电源。正在运行的 macOS 不能当场换卡，因为它的 Metal 对象都在启动时那块 GPU 上。窗口里列出正在
运行的 macOS 虚拟机，并标出还在用另一块卡的。

列出的是上游 Reims 能用的 GPU：Vulkan 1.2 及以上、有同时做图形和计算的队列、能显示到窗口。`gpu-select.exe --list`
输出同样的列表；脚本里可以用 `gpu-select.exe --set auto` 或 `--set <vendor>:<device>`（列表里的十六进制 PCI ID）
设定选择。选择按 Windows 用户保存在 `HKCU\Software\VMware-vGPU` 的 `Gpu` 值里。

核显用电脑自己的内存，比独显慢。

## 注意事项

- **不要挂起虚拟机**：恢复后 macOS 会失去 GPU。要暂停就关掉 macOS。
- **声音。** Intel 版 macOS 26 没有 VMware HD Audio 的驱动，所以虚拟机的引导盘带上
  [VoodooHDA](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port)。它连同 Apple 的 IOAudioFamily 一起编译，
  OpenCore 像加载 VMware-vGPU 自己的驱动那样加载它：不用批准，系统完整性保护（SIP）也保持开启。声音卡顿、撕裂时，
  在 **VMware-vGPU 设置** 里打开“插着电源时不停放 CPU 核心”。
- **VMware Tools** 取自你的 VMware 自带的 `darwin.iso`（12.1.1，unlocker 把它复制进 VMware 的目录）。系统完整性
  保护开着时它的安装程序在 macOS 26 上装不完，所以向导自己放进各部分：共享文件夹的驱动与其他驱动一样放在引导盘上，
  `vmrun` 客体操作登录要用的那个文件在恢复环境里写入。VMware 的显卡驱动不装：VMware-vGPU 借那个设备显示画面。
  新虚拟机的共享文件夹和 VMware 里一样默认关着，在虚拟机设置里打开。第一次用时 macOS 会问“vmware-tools-daemon”
  能否访问网络宗卷上的文件，点“允许”；点之前，读写共享文件夹的 `vmrun` 客体命令会一直等着。终端或 ssh 打开共享
  文件夹可能也要这个“网络宗卷”权限，访达不用。
- **VMware 升级**会覆盖 unlocker 打过补丁的文件，之后 macOS 虚拟机一启动就崩溃、不停重启。升级后第一次启动 macOS
  虚拟机时，VMware-vGPU 会问你要不要先解锁 VMware：同意的话，它关掉 VMware 的窗口、解锁，再启动这台虚拟机。
  **VMware-vGPU 设置** 里的“解锁 VMware”可以单独解锁；新建 macOS 虚拟机时，需要的话也会自动解锁。
- **日志。** 启动器与 GPU 后端把 `vmx-launcher.log`、`vmx-loader.log`、`reims-vmware-host.log` 写在自己旁边，该目录
  不可写时（如安装版）写到 `%TEMP%`。“新建 macOS 虚拟机”向导的日志在 `%LOCALAPPDATA%\VMware-vGPU\logs`。
- Metal 里显卡名为 `AMD - <你的显卡名>`，这是上游 Reims 给 Intel 版 macOS 的名字；“关于本机”里显示显卡自己的名字。

## 从源码构建

要 Visual Studio 2026（“使用 C++ 的桌面开发”，v145 工具集）、PowerShell 7、rustup 与 Git。Rust 用上游 Reims 锁定的
nightly（`reims-vgpu\rust-toolchain.toml`），缺了脚本会装。

```powershell
.\scripts\build.ps1             # 拉齐锁定的上游与 fork，编 VMware-vGPU.slnx（增量）
.\scripts\build.ps1 -Register   # 再登记构建树里的启动器（只这一步提权一次）
.\scripts\build.ps1 -Unpark     # 再让插电时不停放 CPU 核心（只这一步提权一次）
.\scripts\build.ps1 -Test       # 再跑上游 Reims 的单元测试与我们各程序的自测
.\scripts\build.ps1 -Dist       # 发布构建，打包到 artifacts\dist\（加 -Guest <客体 kext> 时也出 setup.exe）
```

[VMware-vGPU.slnx](VMware-vGPU.slnx) 也可以直接在 Visual Studio 里打开。客体的 kext 在 macOS 上编，做法同
[CI](.github/workflows/ci.yml)：Reims 的一套用 `make -C reims-vgpu/guest set`，PCI nub 用
`make -C guest/vmware-pci FORK=<reims-vgpu 的检出>`，声卡驱动用 `make -C guest/voodoohda SRC=<VoodooHDA 的检出>/tranc`。

设计、背后的测量和已知限制见 [PORT-PLAN.md](PORT-PLAN.md) 和 [evidence/](evidence/)。

## 工作原理

VMware 不能给虚拟机加自定义 PCI 设备，所以设备的 BAR 放在客体自己的内存里：

- **OpenCore** 的 `ReservedMemory` 在客体物理地址 0x1FFE00000 留一页（BAR 0，寄存器信箱），在 0x200000000 留 1 GiB
  （BAR 2，库的 region）。OpenCore 还注入客体的 kext（上游的一套、下面的 nub 与 VoodooHDA），所以它们在 SIP 开启时
  照样加载，也不用批准。
- **宿主后端**（[host/reims-vmware-host](host/reims-vmware-host/)，Rust）把客体内存和 BAR 2 交给上游的宿主库
  `reims_vgpu_c.dll`，应答客体的寄存器访问并给客体发中断。它跑在 vmware-vmx 进程里（`reims_vmx.dll`）：启动器
  （[host/vmx-launcher](host/vmx-launcher/)）用 [Detours](https://github.com/microsoft/Detours) 把
  [host/vmx-loader](host/vmx-loader/) 加进 vmx 的导入表，加载器在 vmx 入口之前起后端。客体的寄存器访问走 VMware
  backdoor（命令 0x2A，在 vCPU 线程上应答），宿主借 SVGA 设备的 MSI 叫醒客体。它也能作独立进程
  `reims-vmware-host.exe` 运行。每次 macOS 启动时，它读取“显卡切换”（[host/gpu-select](host/gpu-select/)）里选的
  GPU，告诉上游库（`MESA_VK_DEVICE_SELECT`）。
- **客体 nub**（[guest/vmware-pci](guest/vmware-pci/)，一个 kext）发布一个合成的 `IOPCIDevice`（1234:5247），BAR 指向
  上述内存，上游的 ReimsGraphics 与 RgfxAccelerator 像在 QEMU 上那样驱动它。它还按进程回答 `kern.hv_vmm_present`，
  满足 Apple ID 和软件更新的需要。
- 后端把 Reims 的显示器镜像到 VMware 的 SVGA 屏幕，所以 VMware 窗口直接显示加速后的桌面。

## 目录

| 路径 | 内容 |
|---|---|
| `host/reims-vmware-host/` | 宿主后端：vmx 里的 `reims_vmx.dll` 与独立进程的 `reims-vmware-host.exe` |
| `host/vmx-launcher/`、`host/vmx-loader/`、`host/vmx-shim/`、`host/vmx-common/` | 把后端放进 vmware-vmx：启动器、vmx 里的加载器、拦截映像劫持的机器上用的侧载壳，及共用代码 |
| `host/setup/` | 安装程序与“VMware-vGPU 设置”（`vgpu-setup.exe`），更新、登记、解锁、卸载也能在命令行里做 |
| `host/new-vm/` | “新建 macOS 虚拟机”向导，以及 VMware 自带向导里的提醒（`new-macos-vm.exe`） |
| `host/update/` | 查找、核对新版本并换上，供 `vgpu-setup.exe` 用 |
| `host/gpu-select/` | 开始菜单里的“显卡切换”（`gpu-select.exe`） |
| `guest/vmware-pci/` | 客体 nub kext |
| `guest/opencore/`、`guest/vmware-setup/` | 合进引导盘的 OpenCore 设置，以及无人值守安装在客体里运行的脚本 |
| `guest/voodoohda/` | 声卡驱动的构建 |
| `guest/tools/` | 在客体里运行的检查与测量工具（`metal_check`、`metal_gpu_address` 等） |
| `scripts/` | 构建与打包、锁定的上游（`bootstrap.ps1`）、建虚拟机与安装 |
| `experiments/`、`offline-media/` | 方案设计阶段的一次性实验 |
| `evidence/` | 每次测量的原始记录 |

## 上游与 fork

`scripts/bootstrap.ps1` 按脚本里锁定的提交把这些克隆到仓库旁边：

- [Reims vGPU](https://github.com/steelbrain/reims-vgpu)，取我们 fork 的
  [`vmware-port-master`](https://github.com/sonyps5201314/reims-vgpu/tree/vmware-port-master) 分支；
- [metal2vulkan](https://github.com/steelbrain/metal2vulkan)（Reims 在 Vulkan 上的 Metal 运行时），取我们 fork 的
  [`vmware-port`](https://github.com/sonyps5201314/metal2vulkan/tree/vmware-port) 分支；
- [reims-util](https://github.com/steelbrain/reims-util)（做 OpenCore 引导盘和离线安装盘），取我们 fork 的
  [`vmware-port`](https://github.com/sonyps5201314/reims-util/tree/vmware-port) 分支；
- [VoodooHDA](https://github.com/CloverHackyColor/VoodooHDA)，取我们 fork 的
  [`vmware-port`](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port) 分支，按上游给引导器的编法编：
  Apple 的 IOAudioFamily 740.1 编在里面；
- [Detours](https://github.com/microsoft/Detours)，原样使用。

安装器还用到 [unlocker](https://github.com/sonyps5201314/unlocker)（[DrDonk/unlocker](https://github.com/DrDonk/unlocker)
的 fork）和 reims-util 锁定的 [OpenCore](https://github.com/acidanthera/OpenCorePkg) 发布包。不限于 VMware 的修复以
pull request 提交给上游。

移植时参考过、但不参与构建的：[OC4VM](https://github.com/DrDonk/OC4VM)、
[open-vm-tools](https://github.com/vmware/open-vm-tools)（backdoor 协议），以及
[Mesa](https://gitlab.freedesktop.org/mesa/mesa/-/tree/main/src/gallium/drivers/svga) 和
[Linux](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vmwgfx) 里的 SVGA 设备驱动。

## 许可证

与上游 Reims 相同，`GPL-2.0-or-later OR LGPL-3.0-or-later` 任选其一，见 [LICENSE](LICENSE)。上面列出的项目各自保留
自己的许可证，发布包里附有它们（在 `third-party-licenses` 和 `guest\licenses` 下）。`VoodooHDA.kext` 里含有 Apple 的
IOAudioFamily，其源代码按 Apple Public Source License 1.1 提供，在我们 VoodooHDA fork 的
[`tranc/IOAudioFamily`](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port/tranc/IOAudioFamily) 里。

macOS 和 Metal 是 Apple Inc. 的商标。VMware 和 VMware Workstation 是 Broadcom Inc. 或其子公司的商标。VMware-vGPU 是
独立项目，与 Apple、Broadcom 没有隶属、赞助或认可关系。Apple 的 macOS 许可协议规定了 macOS 可以在哪里运行，是否遵守
由你自己负责。

## 捐赠支持

![image](https://user-images.githubusercontent.com/20564099/120247596-ad225480-c2a6-11eb-82fe-65767385289c.png)
![image](https://user-images.githubusercontent.com/20564099/120248272-0f7c5480-c2a9-11eb-9b92-b6d98cb83089.png)
