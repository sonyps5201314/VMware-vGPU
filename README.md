# VMware-vGPU

让 VMware Workstation（Windows 11 宿主）里的 Intel macOS 26 客体用上宿主的独立显卡做 Metal 加速：直接移植上游
[Reims vGPU](https://github.com/steelbrain/reims-vgpu)，沿用它的 Metal 前端（客体 kext 与 Metal 插件）和 Vulkan 后端，
只把它和 QEMU 绑定的那一层——PCI 设备的寄存器、共享区和中断——换成 VMware 上的实现。

**现状**（宿主 RTX 4060 Laptop，客体 macOS 26.7.3）：客体的系统默认 Metal 设备就是 Reims 设备；Reims 显示器可作主显示器，
WindowServer 经它合成整个桌面；SceneKit（Chess）、Safari WebGL 等第三方程序正确渲染；Metal 空命令往返 p50 约 0.05–0.08 ms（随宿主负载）。
后端缺省跑在 vmware-vmx 进程里，VMware 窗口直接显示加速后的桌面，满屏动画约 60 帧/s（与客体持平）。
细节、数据和已知限制见 [PORT-PLAN.md](PORT-PLAN.md) 的 5b、5c、6 节和 [evidence/](evidence/)。

## 怎么接上的

VMware 不能给客体加自定义 PCI 设备，所以设备的 BAR 放在客体自己的 RAM 里：

- **OpenCore** 的 `UEFI > ReservedMemory` 在客体物理地址 0x1FFE00000 留一页（BAR 0，寄存器信箱）、0x200000000 留 1 GiB（BAR 2，库的 region）。
- **宿主后端** [host/reims-vmware-host](host/reims-vmware-host/)（Rust）把整块客体 RAM 和 BAR 2 交给上游宿主库
  `reims_vgpu_c.dll`，应答客体的寄存器读写、给客体发中断。缺省在 **vmware-vmx 进程里**跑（`reims_vmx.dll`）：映像劫持
  启动器 [host/vmx-launcher](host/vmx-launcher/) 用上游 Detours 把 [host/vmx-loader](host/vmx-loader/) 加进 vmx 的导入表，
  它在 vmx 入口之前起后端；客体的寄存器读写走 VMware backdoor 命令 0x2A（在 vmx 的 vCPU 线程上同步应答），宿主借 SVGA
  设备的 MSI 叫醒客体。机器拦截映像劫持时用侧载壳 [host/vmx-shim](host/vmx-shim/)。也能作独立进程
  `reims-vmware-host.exe` 跑：复制 vmware-vmx 的客体 RAM section，在 BAR 0 的信箱页上应答、置中断位。
- **客体 nub** [guest/vmware-pci](guest/vmware-pci/)（kext）发布一个合成的 `IOPCIDevice`（1234:5247），BAR 指向上述 RAM；
  上游的 ReimsGraphics / RgfxAccelerator 照常按 PCI 匹配驱动它。nub 的线程把宿主置的中断位交给驱动注册的处理函数。
- **上游的改动**在 reims-vgpu fork 的 `vmware-port-master` 分支（锁定的上游提交见 `scripts/bootstrap.ps1`）：寄存器访问在 nub 声明信箱时改走信箱页
  （`guest/kext/src/RgfxRegisterMailbox.hpp`），以及设备像拔出那样撤下时的几处修复。

## 目录

| 路径 | 内容 |
|---|---|
| `host/reims-vmware-host/` | 宿主后端（进程内的 reims_vmx.dll 与独立进程的 reims-vmware-host.exe）；`host/step.ps1` 是桌面启动器"VMware-vGPU 下一步.cmd"运行的步骤 |
| `host/vmx-launcher/`、`host/vmx-loader/`、`host/vmx-shim/`、`host/vmx-common/` | 把后端放进 vmware-vmx：映像劫持启动器（`register.ps1` 登记）、vmx 里的加载器、侧载壳，及共用的起后端、挂 vmx 入口与 Detours 静态库工程（各目录的 vcxproj 在 VMware-vGPU.slnx 里） |
| `guest/vmware-pci/` | 客体 nub kext |
| `guest/voodoohda/` | 客体声卡驱动 VoodooHDA 的构建（fork 在根目录 `VoodooHDA/` 的 `vmware-port` 分支） |
| `guest/tools/` | 客体上的验收与测量工具（metal_check、metal_latency、main_display 等） |
| `scripts/` | 一键构建与打包（build.ps1）、拉取并锁定上游与 fork（bootstrap.ps1）、编上游宿主库（build-reims.ps1）与跑它的测试（test-reims.ps1）、建测试机与免密 ssh、trace 统计 |
| `experiments/` | 方案验证时的一次性实验（客体 RAM 复制、Vulkan 导入等），结果在 evidence/ |
| `offline-media/` | 离线组装测试机安装介质 |
| `evidence/` | 每次实测的原始记录 |

构建依赖由 `scripts/bootstrap.ps1` 克隆到根目录下，不进本仓库：有我方改动的 reims-vgpu、metal2vulkan、VoodooHDA、
reims-util 从我们的 fork（[reims-vgpu](https://github.com/sonyps5201314/reims-vgpu/tree/vmware-port-master)、
[metal2vulkan](https://github.com/sonyps5201314/metal2vulkan/tree/vmware-port)、
[VoodooHDA](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port)、
[reims-util](https://github.com/sonyps5201314/reims-util/tree/vmware-port)）克隆，原样使用的
[Detours](https://github.com/microsoft/Detours) 从上游克隆，版本都锁在脚本里。

只读参考（不克隆，按需自取）：
- [OC4VM](https://github.com/DrDonk/OC4VM)：VMware 上引导 macOS 的 OpenCore 配置。
- [open-vm-tools](https://github.com/vmware/open-vm-tools)：VMware backdoor 与 RPCI 协议（仓库里的 `open-vm-tools/lib/include/backdoor_def.h`）。
- [Mesa 的 svga 驱动](https://gitlab.freedesktop.org/mesa/mesa/-/tree/main/src/gallium/drivers/svga)（含 VMware SVGA
  设备头文件）与 [Linux 的 vmwgfx](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vmwgfx)：SVGA 设备协议
  （显示单元、GMR/GMRFB、命令缓冲、IRQ 与 fence）。

Codex 时期自研的 Metal 设备、wire 与 JK* kext 已在本分支退役，需要时看 main 分支。

## 构建与运行

要 Visual Studio 2026（“使用 C++ 的桌面开发”，v145 工具集）、rustup 与 Git。Rust 用上游 Reims 锁定的 nightly
（`reims-vgpu\rust-toolchain.toml`，缺了脚本会装；本仓库的 `host\reims-vmware-host` 跟它同一个）。

```powershell
.\scripts\build.ps1                 # 拉齐锁定的上游与 fork，用 devenv.com 编 VMware-vGPU.slnx（增量）
.\scripts\build.ps1 -Register       # 再登记映像劫持（只这一步自动提权；撤销用 host\vmx-launcher\register.ps1 -Off）
.\scripts\build.ps1 -Unpark         # 再关掉交流电下的核心停放（同样只这一步提权，见“声音”）
.\scripts\build.ps1 -Test           # 再跑上游 Reims 的单元测试（cargo-nextest，一例一进程；-TestProfile ci 跳过要 GPU 的）
.\scripts\build.ps1 -Dist           # 发布构建（上游 release 配置）并打包到 artifacts\dist\
```

[VMware-vGPU.slnx](VMware-vGPU.slnx) 也可以直接在 VS 里打开：Detours（静态库，上游源码）、vmx-launcher、vmx-loader、
vmx-shim 四个 C++ 工程（共用 [host/common.props](host/common.props)），reims-vgpu-c 与 reims-vmware-host 两个包 cargo 的
Makefile 工程（本地开增量编译）。产物仍在 `target\` 下原来的位置；虚拟机开着时被 vmx 占用的 DLL 会先挪进
`target\inuse\`，新文件写回原位，下次开机生效。

客体里（用 CLT 的 clang 和 MacOSX.sdk）：上游 kext 照上游编；nub 在 `guest/vmware-pci` 下
`make check FORK=<fork 的检出>`，再连同上游的 kext 放进 OpenCore 的 `EFI/OC/Kexts`、在 `config.plist` 的 `Kernel > Add` 里启用。

宿主（进程内，缺省）：登记映像劫持后照常开 macOS 虚拟机即可，启动器只对 guestOS 为 darwin 的虚拟机动作，后端随
vmware-vmx 起停，日志在 `artifacts\vmware-host-auto.log`。登记期间别删 `target\vmx-launcher`（映像劫持指向它）。
`target\vmx-launcher\vmx-host.cfg` 里写 `backend=remote` 即改为由启动器起独立进程的宿主。

宿主（独立进程）：VM 开机后、macOS 进入登录窗口之前运行 `reims-vmware-host.exe`（`reims_vgpu_c.dll` 须在 PATH 中，或用桌面启动器）。
它等到客体 nub 的心跳才写客体内存。macOS 的 WindowServer 运行中来了 GPU 会断言退出，所以客体只在 WindowServer
起来之前见到宿主时才发布设备；宿主来晚了会提示，保持宿主运行、重启客体即可接上。停掉宿主时客体会像拔出设备
那样撤下 Reims 设备，本次启动不再发布，要再用也须重启客体。VMware 的挂起同样丢掉设备（恢复后要重启客体，
原因见 PORT-PLAN.md 第 6 节），要暂停就关掉客体。
`--spin-us` 调客体收中断后的自旋时长（独立进程缺省 500；进程内缺省自动，借到 SVGA 的 MSI 后为 0），见 PORT-PLAN.md 5c。

## 声音

macOS 26 的 Intel 版不再带 AppleHDA，VMware 的 HD Audio（`sound.virtualDev = "hdaudio"`）在客体里没有驱动，系统里一个
音频设备也没有，Safari 播不了带音轨的视频（bilibili 报 6003）。上游 Reims 在 QEMU 上给客体 virtio 声卡（macOS 自带
AppleVirtIOSound 驱动），VMware 没有 virtio 声卡，所以这里用 VoodooHDA 驱动 VMware 的 HDA：

- fork 的 `vmware-port` 分支（Release368 之上）：engine 的时序参数与 BDL 条目数从 personality 读、可用 boot-arg 覆盖；
  [guest/voodoohda/Makefile](guest/voodoohda/Makefile) 按 PCI 类匹配，设 `BufferBlocks 128`（让 VMware 的 5 ms 周期
  铺满缓冲）和 `SampleOffset 512`。`P=<客体 sudo 密码> sh scripts/guest-voodoohda.sh` 在客体编译、装进
  /Library/Extensions 并自动批准（[scripts/guest-kext-approve.py](scripts/guest-kext-approve.py)），之后重启客体。
- vmx：`sound.maxPeriodSizeMS = "5"`、`sound.dmaRateGain = "1024"`；`priority.grabbed` / `priority.ungrabbed = "high"`。
- 宿主：交流电下关掉核心停放（以管理员运行 [scripts/host-core-parking.ps1](scripts/host-core-parking.ps1) `-Unpark`，
  `-Restore` 恢复）。停放时几个空转的 vCPU 占满少数没停放的核，其余 vCPU 就绪了也要等约 30 ms，客体 Core Audio
  因此跳周期，听起来像喇叭撕裂。
- 排查经过与测量：[evidence/2026-12-25/guest-audio/](evidence/2026-12-25/guest-audio/)。
