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
- VMware 窗口直接显示加速后的桌面，约 60 帧/秒，分辨率跟随窗口大小。
- Metal、SceneKit、Core Animation 应用、Blender，以及 Safari 的 WebGL 和 WebGPU 都正确绘制。
- 经 VMware 的 HD Audio 出声、Apple ID 登录、软件更新都可用。
- 有两块显卡的电脑上，开始菜单的“显卡切换”让 macOS 重启后换用另一块：除 NVIDIA 独显外，CPU 的 Intel 核显
  （Core i9-13900HX）也测过。
- 一条命令建好虚拟机、从 Apple 下载 macOS、安装并建好账户，全程不用点。

上游 Reims 仍是测试版，应用跑得怎样还取决于你的显卡和驱动。其他显卡、宿主和 macOS 版本没有测过。

## 要求

- 64 位 Windows 11。Windows 10 没有测过。
- VMware Workstation Pro，测试用的是 26.5.0。安装器会用 [unlocker](https://github.com/sonyps5201314/unlocker) 在其中
  解锁 macOS 客体。
- Reims 支持其 Vulkan 驱动的显卡。有两块显卡的电脑默认用独立显卡，也可以[换成另一块](#切换显卡)。
- [PowerShell 7.2](https://learn.microsoft.com/powershell/scripting/install/installing-powershell-on-windows) 或更新版本。
- 约 60 GB 空闲磁盘空间给虚拟机（虚拟磁盘最大可涨到 128 GB），另约 20 GB 给它做的安装盘镜像。
- 16 GB 或更多内存：虚拟机占 8 GB。

## 开始使用

1. 从 [Releases](https://github.com/sonyps5201314/VMware-vGPU/releases) 下载 `VMware-vGPU-<版本>-windows-x64.zip`，
   用 `SHA256SUMS` 核对，解压到一个会一直保留的目录，例如 `C:\VMware-vGPU`。然后在该目录的 PowerShell 7 里运行
   `Get-ChildItem -Recurse | Unblock-File`，让 Windows 允许运行下载来的脚本。
2. 在该目录**以管理员身份**打开 PowerShell 7，运行：

   ```powershell
   .\register.ps1                    # 让 macOS 虚拟机经 VMware-vGPU 的启动器启动
   .\host-core-parking.ps1 -Unpark   # 建议：防止虚拟机声音撕裂（见“注意事项”）
   ```

   `register.ps1` 让 Windows 经旁边的启动器启动 `vmware-vmx.exe`（一项“映像劫持”设置）。启动器只给 macOS 虚拟机
   起 GPU 后端，其他虚拟机照原样启动。它还会在开始菜单里添加 **VMware-vGPU 显卡切换**。
3. 在同一目录以普通身份打开 PowerShell 7，运行：

   ```powershell
   .\scripts\install-macos-vm.ps1 -Path D:\VMs\macOS -Version 26 -UserName alice -AutoLogin
   ```

   它先问要建的账户的密码，之后全部自动进行：
   - VMware 还没解锁 macOS 客体时先解锁（弹一次 UAC；解锁会停掉 VMware 的服务，先关掉开着的虚拟机）；
   - 建虚拟机（8 GB 内存、8 核、128 GB 磁盘），从 Apple 下载 macOS 26，每块都按 Apple 的哈希校验；
   - 安装 macOS、建账户、跳过设置助理，打开远程登录，登录用的密钥放在虚拟机目录的 `ssh` 文件夹；
   - 经虚拟机的 VNC 服务（只监听本机，用完关掉）在系统设置里批准声卡驱动，然后开机。

   在测试机上，安装盘下好之后整个过程约半小时。账户名和密码只能用 ASCII 字符。
4. 以后在 VMware Workstation 里照常打开并启动这台虚拟机即可。

安装盘的其他来源：`-PrintUrls` 列出 Apple 的直链给下载工具用，再用 `-Package <InstallAssistant.pkg>` 导入下好的文件
（逐块校验）；`-Installer <镜像>` 直接用已有的离线安装盘镜像。`scripts\install-macos-vm.ps1` 开头的注释说明了每个
选项，例如 `-Language`、`-MemoryMB`、`-Cores`、`-DiskGB`。

如果几次重试后仍没能自动批准声卡驱动，会弹出窗口请你到虚拟机里“系统设置 > 隐私与安全性”下手动点**允许**。遇到这种
情况请[提交 issue](https://github.com/sonyps5201314/VMware-vGPU/issues)。

## 切换显卡

有不止一块 GPU 的电脑（比如 CPU 带 Intel 核显、另有 NVIDIA 独显的笔记本）上，macOS 默认用独显。要换一块，从开始菜单
打开 **VMware-vGPU 显卡切换**，选好显卡后点“应用”。选择在 macOS 下次启动时生效：重启 macOS（苹果菜单 > 重新启动）
即可，不必关闭虚拟机电源。正在运行的 macOS 不能当场换卡，因为它的 Metal 对象都在启动时那块 GPU 上。窗口里列出正在
运行的 macOS 虚拟机，并标出还在用另一块卡的。

列出的是上游 Reims 能用的 GPU：Vulkan 1.2 及以上、有同时做图形和计算的队列、能显示到窗口。`gpu-select.exe --list`
输出同样的列表；脚本里可以用 `gpu-select.exe --set auto` 或 `--set <vendor>:<device>`（列表里的十六进制 PCI ID）
设定选择。选择按 Windows 用户保存在 `HKCU\Software\VMware-vGPU` 的 `Gpu` 值里。

核显用电脑自己的内存，比独显慢。上游在核显上就地绘制客体的表面，屏幕宽度因此是 16 像素的倍数：VMware 窗口比这宽
几个像素时，画面两边会留下合计最多 15 像素的黑边。

## 注意事项

- **不要挂起虚拟机**：恢复后 macOS 会失去 GPU。要暂停就关掉 macOS。
- **声音。** Intel 版 macOS 26 没有 VMware HD Audio 的驱动，所以安装器装上
  [VoodooHDA](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port)。Windows 停放 CPU 核心时，虚拟机空转的 vCPU
  挤在剩下的少数核心上，声音会撕裂。`host-core-parking.ps1 -Unpark` 让电脑插着电源时所有核心都不停放，`-Restore`
  恢复原样。
- **保留解压目录。** 登记指向你解压的目录，挪了位置要在新位置再运行一次 `register.ps1`。`register.ps1 -Off` 撤销登记
  并删掉开始菜单里的项。
- **VMware 升级**会覆盖 unlocker 打过补丁的文件，升级后再运行一次 `scripts\unlocker.ps1`。
- **日志**写在启动器旁边的 `reims-vmware-host.log`，该目录不可写时写 `%TEMP%\reims-vmware-host.log`。
- Metal 里显卡名为 `AMD - <你的显卡名>`，这是上游 Reims 给 Intel 版 macOS 的名字；“关于本机”里显示显卡自己的名字。

## 从源码构建

要 Visual Studio 2026（“使用 C++ 的桌面开发”，v145 工具集）、rustup 与 Git。Rust 用上游 Reims 锁定的 nightly
（`reims-vgpu\rust-toolchain.toml`），缺了脚本会装。

```powershell
.\scripts\build.ps1             # 拉齐锁定的上游与 fork，编 VMware-vGPU.slnx（增量）
.\scripts\build.ps1 -Register   # 再登记构建树里的启动器（只这一步提权一次）
.\scripts\build.ps1 -Unpark     # 再关掉插电时的核心停放（只这一步提权一次）
.\scripts\build.ps1 -Test       # 再跑上游 Reims 的单元测试
.\scripts\build.ps1 -Dist       # 发布构建，打包到 artifacts\dist\
```

[VMware-vGPU.slnx](VMware-vGPU.slnx) 也可以直接在 Visual Studio 里打开。客体的 kext 在 macOS 上编，做法同
[CI](.github/workflows/ci.yml)：Reims 的一套用 `make -C reims-vgpu/guest set`，PCI nub 用
`make -C guest/vmware-pci FORK=<reims-vgpu 的检出>`，声卡驱动用 `make -C guest/voodoohda SRC=<VoodooHDA 的检出>/tranc`。

设计、背后的测量和已知限制见 [PORT-PLAN.md](PORT-PLAN.md) 和 [evidence/](evidence/)。

## 工作原理

VMware 不能给虚拟机加自定义 PCI 设备，所以设备的 BAR 放在客体自己的内存里：

- **OpenCore** 的 `ReservedMemory` 在客体物理地址 0x1FFE00000 留一页（BAR 0，寄存器信箱），在 0x200000000 留 1 GiB
  （BAR 2，库的 region）。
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
| `host/gpu-select/` | 开始菜单里的“显卡切换”（`gpu-select.exe`） |
| `guest/vmware-pci/` | 客体 nub kext |
| `guest/opencore/`、`guest/vmware-setup/` | 合进引导盘的 OpenCore 设置，以及无人值守安装在客体里运行的脚本 |
| `guest/voodoohda/` | 声卡驱动的构建 |
| `guest/tools/` | 在客体里运行的检查与测量工具（`metal_check`、`metal_gpu_address` 等） |
| `scripts/` | 构建与打包、锁定的上游（`bootstrap.ps1`）、建虚拟机与安装、解锁 VMware |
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
  [`vmware-port`](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port) 分支；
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
自己的许可证，发布包里附有它们（在 `third-party-licenses` 和 `guest\licenses` 下）。

macOS 和 Metal 是 Apple Inc. 的商标。VMware 和 VMware Workstation 是 Broadcom Inc. 或其子公司的商标。VMware-vGPU 是
独立项目，与 Apple、Broadcom 没有隶属、赞助或认可关系。Apple 的 macOS 许可协议规定了 macOS 可以在哪里运行，是否遵守
由你自己负责。

## 捐赠支持

![image](https://user-images.githubusercontent.com/20564099/120247596-ad225480-c2a6-11eb-82fe-65767385289c.png)
![image](https://user-images.githubusercontent.com/20564099/120248272-0f7c5480-c2a9-11eb-9b92-b6d98cb83089.png)
