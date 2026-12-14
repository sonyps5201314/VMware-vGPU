# VMware-vGPU

在 Windows Workstation 上验证 macOS 26 客体向独立 Reims 后端提交 Metal 工作的可行性。

**Intel macOS Tahoe 26.7.3（25G342）已通过系统默认设备和主屏设备两种入口使用 Windows 的 RTX 4060 Laptop GPU。** 主屏路径要求在开机时将加速器挂到 VMware 显示 PCI 设备下，并保持同一节点直到绘制结束。在线新发布的节点只能保证经过实测的默认设备路径。插件临时安装，退出后撤销。普通应用的兼容范围有限，WindowServer 桌面 GPU 合成尚未实现。

### 主屏显示状态与硬件输出

目录驱动 1.17.0 可将绑定管线的颜色状态和有效刷新进度提供给 Windows 的 Reims 显示端。仅在主屏服务显式启用 `--display-output` 时使用，默认路径不变。见[实机记录与命令](evidence/2026-12-14/display-output/README.md)。图层命令仍由应用发出，WindowServer 自身的 Metal 合成尚未通过。

### 系统 Core Animation 的实测范围

[客体的 CARenderer](https://developer.apple.com/documentation/quartzcore/carenderer) 已能在普通应用进程中通过系统 Metal 设备合成多层图像。QuartzCore 自己建立渲染管线，使用它随系统安装的着色器库。Windows 的 Reims 后端在 RTX 4060 Laptop GPU 上执行。支持本次使用的裁剪区域、顶点布局与偏移更新、索引绘制、片元采样和源覆盖混合。五幅 1080p 可见画面的[实际屏幕像素和回读摘要](evidence/2026-12-14/ca-renderer/release-primary/animation/verified.json)均与独立计算相符。

可在下面的系统服务命令中加 `--verify-core-animation`，需要 1 倍缩放和可容纳 1920 × 1080 窗口的桌面。已核验的本机构建为 `system-service-20261214-201121-120346`。[重放命令、三组结果和失败样本](evidence/2026-12-14/ca-renderer/README.md)包含首帧预热限制及透视、光照的反例。

主屏试验中发出这些合成命令的是普通进程 1185。同一启动的 [WindowServer 203](evidence/2026-12-14/ca-renderer/release-primary/control.json) 未打开 Metal 设备，[软件合成](evidence/2026-12-14/ca-renderer/release-primary/boot/composition.json)仍然生效。

### 在启动卡住时附加内核调试器

**专用 Tahoe 已启用 Windows 本机 GDB 调试接口和串口日志。** 卡住时先采样，保留现场。以下命令无须客体 SSH、桌面登录或 VMware Tools。

```powershell
$python = ".\artifacts\ssh-env\Scripts\python.exe"
& $python -X utf8 scripts/tahoe_debug.py status
& $python -X utf8 scripts/tahoe_debug.py sample --count 3
```

调试器仅监听回环地址的 48864 端口。附加会短暂停住客体，本机其他进程也可能使用该接口。自动部署和主屏重启已接入等待期诊断，采样后脱离，不自动硬复位。参见[交互调试、符号及恢复原配置](scripts/tahoe_debug.md)和[启动现场记录](evidence/2026-12-14/boot-trace/README.md)。

本次已抓到[真实的启动停滞](evidence/2026-12-14/prelogin/README.md)。XNU 已运行，Lilu 1.7.2 在等待主板信息。用 OpenCore DataHub 提前提供同一台 VMware 的原始主板值后，已多次正常重启。可用 `board-status` 核对，`board-off` 单独撤回，详见[调试说明](scripts/tahoe_debug.md)。不能用本次调用栈给以前两次未采样的故障归因。

### 在专用 Tahoe 上更新目录驱动

运行 [发布脚本](scripts/tahoe_driver.py)，默认读取本机已核验的 Tahoe 账号和 SSH 公钥指纹。在终端输入一次测试机登录密码。需要批准时，脚本会用客体 Mac 的 CUA 正常操作系统设置，自动批准、重启，再核对安装包、辅助内核集合和内核实际加载的 UUID。[同版本重复发布](evidence/2026-12-14/cua-deploy/repeat.json)核对到驱动已就绪后直接返回，不需要点击或重启。

```powershell
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_driver.py --driver catalog deploy
```

[1.13.1 到 1.13.2 的单次发布记录](evidence/2026-12-14/cua-deploy/deploy.json)包含一次旧驱动仍被持有时的准备重启和一次系统批准后的重启。默认等待 600 秒。中断后可把命令末尾改成 `resume`，用 `--manual-approval` 可保留人工审批。已验证的范围是该机简体中文桌面上的 JKVgpuCatalog 更新。详见[使用说明和中断恢复](scripts/tahoe_cua.md)。

### 登录前的 Metal 服务试验

目录驱动 **1.16.1** 已支持一次性启动服务窗口。已用正常系统批准流程更新并核对实际加载的 UUID。[实验记录](evidence/2026-12-14/prelogin/README.md)包含登录前设备通知和实际 GPU 拷贝、登录时后台组件的拒绝点、窗口服务日志和清理结果。

`--prelogin` 只用于这台专用测试机，需要 `--primary --surface-client --defer-metal control-metal` 和已验收的 `--build`。默认仍在桌面登录后上线。该实验会重启测试机，在登录前暴露系统 Metal 设备，可能使登录项提前退出，发现异常时会撤销服务。它不改变系统的插件加载策略。

[完整跨登录验收](evidence/2026-12-14/prelogin/primary/boot-gpu.json)中，普通应用打开 Metal 设备的时间早于 WindowServer 首次打开显示管线的时间。该应用在桌面登录前拿到了三次 GPU 拷贝回执。登录后主屏和默认设备一致。两个后台应用的持久队列已在停服时回收，Spotlight 在设备撤回后的请求仍会失败。WindowServer 自身未打开 Metal 设备，仍有[平台拒载](evidence/2026-12-14/prelogin/primary/boot/display-service.txt)和[软件合成](evidence/2026-12-14/prelogin/primary/boot/composition.json)记录。

独立在线回归可用以下命令，无需重启。

```powershell
$python = '.\artifacts\ssh-env\Scripts\python.exe'
$config = Get-Content -LiteralPath '.\artifacts\cua-guest\connection.json' -Raw | ConvertFrom-Json
& $python -X utf8 -u scripts/tahoe_system_service.py --user $config.user --host-key $config.host_key --pci --slots 4 --verify-views --verify-primitive --verify-queues --seconds 12
```

`--verify-views` 使用独立的普通程序核对托管缓冲区上的纹理视图。[两次源数据变化和回读](evidence/2026-12-14/prelogin/view/view.txt)均已在 Windows GPU 上核验。

### 主屏关联的实机结果

目录驱动从 **1.15.2** 起 在 `control-metal` 模式先关联主屏，等普通应用从同一系统 Metal 设备完成实际 GPU 拷贝后，再由持有发布连接的进程启用事务能力。加上 `--verify-modes` 会切换并恢复这台测试机的主屏分辨率。实机复现可采用下方带 `--primary --surface-client` 的系统服务命令，附加 `--defer-metal control-metal --verify-modes`。该模式在停服后可能再重启一次，回收系统保留的 AGDC 节点。

见[各版本的实机对照](evidence/2026-12-14/display-completions/README.md)。两个早期版本在 Metal 设备就绪前创建了事务型显示对象，引发 WindowServer 的设备创建断言，**不要部署 1.15.0 或 1.15.1**。该版已核对[能力切换顺序](evidence/2026-12-14/display-completions/primary/control.json)和[实际主屏模式](evidence/2026-12-14/display-completions/primary/modes.json)。六个原版应用合计绘制 766 帧，像素和资源核验通过。现有 WindowServer 没有在能力开启后重新查询，系统仍拒载该进程所需的用户态插件，桌面使用软件合成。

1.14.1 新增实验选项 `--defer-metal control-metal`，仅搭配 `--primary --surface-client` 使用。它会重启专用测试机，若系统在停服后仍持有图形控制服务，还会再正常重启一次并检查归属与回收。实测 [GPUWrangler 同组配对](evidence/2026-12-14/boot-trace/primary/control.json)，WindowServer 已能读取显示表，仍未向项目 GPU 提交桌面合成。[普通应用验收](evidence/2026-12-14/boot-trace/primary/stopped.json)在同一主屏设备上完成六个原版示例的 742 帧绘制。

1.13.2 实测中，[五次恒等颜色事务](evidence/2026-12-14/color-linear/results.json)均成功直通，[主屏颜色表](evidence/2026-12-14/color-linear/screen-gamma.json)三通道最大误差为零。五次均未写硬件颜色表，未提交新画面。提前订阅的应用在同一主屏取得设备并提交了三次 GPU 工作。[WindowServer](evidence/2026-12-14/color-linear/boot/composition.json) 仍使用软件合成，[系统日志](evidence/2026-12-14/color-linear/boot/display-service.txt)记录了该进程拒绝加载非平台插件，尚无属于它的 GPU 渲染队列。

[主屏应用](evidence/2026-12-14/primary/observed.json)只使用 `CGDirectDisplayCopyCurrentMetalDevice(CGMainDisplayID())` 选取绘图设备。另一进程使用 `MTLCreateSystemDefaultDevice`。两者与独立的 Aqua 和端口查询返回相同的注册表编号 4294968515。诊断进程内 IOKit、SkyLight 和 Metal 的端口均为 9755。两个进程通过独立队列完成[五帧合成和 809,935 像素核验](evidence/2026-12-14/primary/verified.json)。[Windows 宿主记录](evidence/2026-12-14/primary/host.txt)可与[队列归属](evidence/2026-12-14/primary/provider.txt)对应。[启动记录](evidence/2026-12-14/primary/boot/study.json)中 WindowServer 的类型 0 和类型 4 打开均返回不支持，没有自己的 GPU 队列。

[原显示分组](evidence/2026-12-14/boot-display/display-service.txt)把 framebuffer 和项目加速器列在两块设备。改为[同一个 PCI 父设备](evidence/2026-12-14/pci-display/display-service.txt)后，WindowServer 读取了 IOAccelIndex 并实际尝试打开显示管线。[旧节点关闭后再发布](evidence/2026-12-14/pci-display/service/route.json)时，SkyLight 仍持有已撤销的旧编号，主屏查询为空。即使系统默认设备可用，仍应核对主屏 ID 和真实绘图。

## 运行系统 Metal 前台服务

最新一次[主屏会话](evidence/2026-12-14/depth/primary/stopped.json)中，默认设备和主屏设备的编号均为 4294968499。14 个客户端会话均已回收。六个未经修改的 Apple 示例共提交 766 帧。其中 [05-perspective](evidence/2026-12-14/depth/primary/05-perspective/verification.json) 每帧绘制 32 个立方体，[06-lighting](evidence/2026-12-14/depth/primary/06-lighting/verification.json) 每帧绘制 1,000 个。两者各取三幅 VIX 画面，对照回读摘要和 CPU 投影、遮挡、颜色。详见[实机结果与失败对照](evidence/2026-12-14/depth/README.md)。[WindowServer](evidence/2026-12-14/depth/primary/boot/composition.json)仍报告软件合成。

RGFXM5 增加私有 Depth16Unorm 和 Depth32Float 深度纹理、深度比较和写入、附件保存及加载、背面剔除与绕序。RGFXM6 为支持该能力的系统发布设备增加 8 个独立的普通大缓冲槽，每个最大 1 MiB，保留原先 8 个小缓冲和 4 个图层槽。未协商此能力的普通缓冲上限仍是 64 KiB。整块回读可用 op9，局部回读保留 op4。

RGFXM4 复用 Reims 的[函数参数编码器](https://developer.apple.com/documentation/metal/mtlfunction/makeargumentencoder%28bufferindex%3A%29)、编译器生成的布局和 [useResource](https://developer.apple.com/documentation/metal/mtlrendercommandencoder/useresource%28_%3Ausage%3A%29) 声明。当前支持顶点函数的扁平参数缓冲、只读托管缓冲引用和索引实例化。为避免图层与参数、顶点和逐帧资源争用槽位，该版将普通缓冲记录和大图层回读记录分开，分别最多 8 和 4 个。接口范围及旧版失败见[实测说明](evidence/2026-12-14/argument-buffers/README.md)。[WindowServer](evidence/2026-12-14/argument-buffers/primary/boot/composition.json) 仍报告软件合成。

在 [同一次主屏会话](evidence/2026-12-14/queue-isolation/desktop/stopped.json) 中，七个进程先后取得同一个系统设备。客体在首个保活信号到达时仍只发布显示节点，等插件和后端就绪再单独激活。两个进程分别遇到 Windows 后端和客体传输层暂不支持的操作时，服务只撤销对应的应用会话。该应用的在途命令会收到 [Metal 错误状态](https://developer.apple.com/documentation/metal/mtlcommandbufferstatus/error)，不写回失败的图像。其他应用可继续提交，新进程可复用槽位。原版 Apple 01-primitive 在故障后完成 [106 次绘制](evidence/2026-12-14/queue-isolation/desktop/verification.json)。这不包括同进程重建设备，也不包括全局网络故障的恢复。

系统设备还可向 Windows 提交没有编码器的命令缓冲和空拷贝编码器，分别维护提交序号和栅栏轮转。运行时着色器可绘制三角形及三角形条带，并可从非零顶点开始。[双进程条带绘制](evidence/2026-12-14/queue-isolation/primary/verified.json)中，每个进程都使用两条队列，五次屏幕采样与原三角形路径逐幅相同。详见[实机记录及失败对照](evidence/2026-12-14/queue-isolation/README.md)。

1.11.0 起，`--primary --surface-client` 默认先建立主屏关联，等真实 GPU 服务就绪后再在同一设备上发布 Metal 插件属性。支持 Metal 设备通知的程序可提前启动。只在启动时查询一次设备的程序仍应等服务就绪。加上 `--verify-hotplug` 可验证在服务启动前订阅的应用会收到设备加入通知，并直接使用该设备完成真实 GPU 提交。可用 `--immediate-metal` 保留原有发布顺序。

[同一观察进程](evidence/2026-12-14/deferred/report.json)最初未发现 GPU，随后收到了 Metal 设备加入和移除通知。另一[独立应用](evidence/2026-12-14/deferred/waiting.txt)收到通知后复制了 49,152 字节，默认和主屏 GPU 都是 4294968496。四路上游程序合计提交 6,418 次，Apple 原版窗口绘制 [138 帧](evidence/2026-12-14/deferred/verification.json)，[VIX 区域](evidence/2026-12-14/deferred/frame.png)通过未改动的像素判据。[这一启动会话](evidence/2026-12-14/deferred/diagnostics.json)未见新增系统和用户崩溃报告。曾尝试提前提供离线设备能力，但 [RenderBox 申请资源时发生崩溃](evidence/2026-12-14/early-discovery-failure/README.md)，该路径已经撤下。

1.9.0 实测时 [system_profiler 报告 Metal 支持](evidence/2026-12-14/ioaccel-flush/profiler.json)，[撤销后](evidence/2026-12-14/ioaccel-flush/profiler-after.json)该字段消失。真实 [WindowServer 203](evidence/2026-12-14/ioaccel-flush/surfaces.json) 完成 1,592 次区域设置、777 次写锁、777 次解锁和 777 次刷新。这些是 CPU 对原有显示内存的操作，GPU 合成计数仍为零。

**WindowServer 的加载阻塞已经在开机前安装插件的条件下复现。** [启动日志](evidence/2026-12-14/preinstall/boot/display-service.txt)显示平台库验证拒绝加载 JKIOGPU。启动程序的签名要求和驱动批准独立，见 [Apple 代码签名说明](https://developer.apple.com/library/archive/documentation/Security/Conceptual/CodeSigningGuide/Procedures/Procedures.html)。该轮[窗口服务](evidence/2026-12-14/preinstall/summary.json)已绑定主屏并能访问显示内存，没有 Metal 设备连接或 GPU 队列。先于服务就绪的[观察程序](evidence/2026-12-14/preinstall/report.json)仍然未能刷新枚举。新进程中的[四路应用](evidence/2026-12-14/preinstall/sessions.json)和[Apple 原版程序](evidence/2026-12-14/preinstall/verification.json)完成真实绘制。

1.8.0 起仅对已经绑定管线的同一任务借用已有映射，按 Reims 的区域算法核对模式、地址范围和行距。依据 [Apple IOMemoryDescriptor](https://github.com/apple-oss-distributions/xnu/blob/main/iokit/IOKit/IOMemoryDescriptor.h) 的 `kIOMapReference` 约定，找不到现有映射就返回失败。[1.8.0 的实测](evidence/2026-12-14/ioaccel-reference/surfaces.json)存在 732 次未支持的刷新。1.9.0 在实际写锁释放后做存储同步，只接受对应的一次刷新，不产生 GPU 完成事件。离线命令为 `scripts/verify_ioaccel_surfaces.py evidence/2026-12-14/ioaccel-flush`。

1.7.0 可用 `--primary --surface-client` 同时启用显示管线和类型 0 的显示表面。仅支持调用者自己提供的像素内存。[普通进程](evidence/2026-12-14/ioaccel-surface/caller/verified.json)验证了读写锁、行距和释放复用。[真实 WindowServer 的 12 个表面](evidence/2026-12-14/ioaccel-surface/boot/study.json)已能打开，尚未支持没有自带缓冲区的区域设置。[应用提交 8,947 次](evidence/2026-12-14/ioaccel-surface/sessions.json)和[原版示例 90 帧](evidence/2026-12-14/ioaccel-surface/verification.json)均正常。

目录驱动从 1.5.0 起在 `--primary` 基础上接受 `--display-pipe`。真实 [WindowServer 两次绑定成功](evidence/2026-12-14/display-association/boot/study.json)。[普通进程校准](evidence/2026-12-14/display-association/unprivileged.json)验证显示绑定的权限限制。该选项未实现桌面合成。对照记录还包括[主屏服务状态](evidence/2026-12-14/display-association/stopped.json)、[四路 8,400 次提交](evidence/2026-12-14/display-association/sessions.json)及[原版应用的 105 帧](evidence/2026-12-14/display-association/verification.json)。

1.6.0 开始复用 Reims 的事务队列和通知布局，支持创建事务、核对编号及对无任何变化的空事务查询完成状态。[独立启动实测](evidence/2026-12-14/display-transactions/analysis.json)中 WindowServer 开始五笔事务。选择器 7 传入的颜色请求未支持，随后的 280 字节提交除编号外均为零，五笔都未提交新显示表面，也没有完成回执。类型 0 显示表面仍未打开，窗口服务没有绘图队列。可用 `scripts/verify_display_transactions.py evidence/2026-12-14/display-transactions` 核对原始记录。

系统服务现在支持在**同一个 Metal 设备上创建两条命令队列**。两个队列共享缓冲、纹理和管线，分别维护在途配额、栅栏和回调。Windows 为每条队列建立独立的 Reims 提交环与完成环。客体与宿主之间仍共用该进程的传输通道，第二条队列启用后逐条处理命令。当前每个设备会话最多创建两条，应用释放队列后还不能在同一设备会话申请第三条。默认在途配额为 8，指定配额支持 1 至 64。参见 [Apple 的命令队列接口](https://developer.apple.com/documentation/metal/mtldevice/makecommandqueue%28maxcommandbuffercount%3A%29)。

系统设备支持先建资源再取命令队列。运行时可同时持有多个库和管线，顶点和片元函数可以来自不同的库，每次库消息最多 16 KiB。[早期双进程实验](evidence/2026-12-14/multi-library/verified.json)分别从着色器库和托管缓冲开始，在显式请求队列前完成管线配置。最新的[主屏实测](evidence/2026-12-14/primary-queues/verified.json)由生产者用两条队列分别画背景和前景，另一进程从主屏取设备，用另外两条队列交替合成。五次 VIX 采样共 809,935 个像素，回读和屏幕均匹配独立参考。

[原版 present_probe 的实测](evidence/2026-12-14/device-queues/present/README.md)另外确认，动态内容在屏幕上发生了变化，但应用收到的呈现时间仍是零。不能使用这些回调推断实际呈现帧率。以上应用提交均未计入 WindowServer 桌面加速。

[同版 1080p 复测](evidence/2026-12-14/multi-library/regression/drawable.json)中 24 幅桌面图像共 16,329,438 像素，与旧版 RGB、BGRA 摘要均一致。两对预热后 12 对同图回读中 op9 更快 11 次，op4 与 op9 中位数分别为 45.849 和 34.269 毫秒。另见[队列提前退出与释放](evidence/2026-12-14/multi-library/regression/queues.json)、[原版 Apple 应用 80 帧](evidence/2026-12-14/multi-library/service/verification.json)和[四进程 7,513 次提交](evidence/2026-12-14/multi-library/service/sessions.json)。

当前系统服务允许 Metal 应用在 Reims 拒绝着色器库或绘制管线后继续使用原队列。使用 `scripts/tahoe_surface_mix.py --retry-shaders` 并传入下方的测试机参数，在两条活动队列上复测。见[拒绝与重试顺序](evidence/2026-12-14/shader-recovery/verified.json)、[宿主翻译器原因](evidence/2026-12-14/shader-recovery/host.txt)和[原版程序 VIX 复测](evidence/2026-12-14/shader-recovery/service/verification.json)。仅处理设备明确报告的这两类拒绝，传输错误和其他后端异常仍可能导致服务中断。

新构建默认由 macOS 系统域的 [launchd](https://developer.apple.com/documentation/xpc/launch_activate_socket) 管理两个本地套接字，GPU 进程以当前桌面用户身份执行。Windows 端仍控制启动和撤销，不写入开机目录。控制端点仅向测试用户授权，绘图端点另向图形服务账号授权，并在服务器核对对端身份。停服时依次撤销图形节点、排空队列、移除插件、卸载临时任务并核对目录。可用 `--transport private` 运行原来的用户私有端点。指定旧构建时默认保留其原接入方式。

适用于已配置好本仓库四个内核扩展的 Tahoe 测试机。该实验会改变整个客体的设备枚举，可能使图形会话退出。先保存工作并确认测试机快照可用。普通进程可以在服务启动后自行调用系统 API，程序无需携带 JKIOGPU。当前已实测共享缓冲复制和填充、sRGB 图层清屏、运行时 MSL 编译、简单的托管顶点绘制和跨进程 IOSurface 图层合成，仍不宜用作日常桌面驱动。

1.3.0 版本的[在线显示管线实测](evidence/2026-12-14/display-pipe/verified.json)中，WindowServer 读取了设备的两个插件属性，随后[系统日志](evidence/2026-12-14/display-pipe/observed.json)记录平台库验证拒载。该进程未打开项目加速器，未建立 GPU 队列。发布、切换分辨率、恢复和双进程合成期间，驱动收到的类型 4 请求均为零。独立程序随后各打开一次类型 4 和 5，成功校准计数。运行 `scripts/tahoe_surface_mix.py --probe-display` 并传入上述测试机参数可复测。离线执行 `scripts/tahoe_surface_mix.py --verify evidence/2026-12-14/display-pipe` 只核对记录和像素，返回成功不表示桌面已经加速。

```powershell
$python = '.\artifacts\ssh-env\Scripts\python.exe'
$config = Get-Content -LiteralPath '.\artifacts\cua-guest\connection.json' -Raw | ConvertFrom-Json
& $python -X utf8 -u scripts/tahoe_system_service.py --user $config.user --host-key $config.host_key --primary --surface-client
```

在上述启动命令后加 `--verify-hotplug --verify-queues --verify-isolation` 可按顺序完成设备通知、双队列和错误隔离验收。`--verify-primitive` 运行 01，`--verify-arguments` 运行 02 和 03，`--verify-instancing` 运行 04，`--verify-depth` 运行深度与大缓冲独立对照以及 05 和 06。窗口定位用客体 CUA，实际像素用 VIX。已退出且核验通过的系统服务构建可用 `--build` 复用，省略该参数可重新编译。下面两条实机命令都会重启测试机，最后两条只读取已存结果。

```powershell
& $python -X utf8 -u scripts/tahoe_system_service.py --user $config.user --host-key $config.host_key --primary --surface-client --verify-hotplug --verify-queues --verify-isolation --verify-primitive --verify-arguments --verify-instancing --verify-depth --slots 2 --seconds 70 --build system-service-20261214-201121-120346
& $python -X utf8 -u scripts/tahoe_surface_mix.py --user $config.user --host-key $config.host_key --primary --dual-queues --triangle-strip --build system-service-20261214-201121-120346
& $python -X utf8 scripts/tahoe_surface_mix.py --verify evidence/2026-12-14/queue-isolation/primary
& $python -X utf8 scripts/verify_metalcpp_triangle.py evidence/2026-12-14/depth/primary --sample 06-lighting
```

**上面的 `--primary` 会重启专用 Tahoe 虚拟机。** 启动前先保存工作。服务安装一次性 launchd 任务，重启后等待原用户的桌面，验证 SSH 主机密钥和主屏关联，随后接受普通应用。可追加 `--seconds 65` 定时关闭。省略 `--primary` 可在不重启的情况下只验证应用默认设备。单独传 `--pci` 可验证在线挂接，不保证现有桌面重新分配设备。每次主屏运行需要重新启动，因为已结束的设备端口可能被当前图形会话保留。前台客户端按 Q 后等待正常清理。延后发布时，控制器最多等候桌面 420 秒，开机节点最多等待激活 480 秒。激活后约二十秒未收到新心跳会撤销节点。异常中断后先核对启动目录、临时插件和任务状态。主屏合成测试也可用 `--boot-publication surface-mix-运行目录名/boot` 接续尚未激活的节点。

若只想验证默认设备，省略 `--primary` 时还需省略 `--surface-client` 和 `--display-pipe`。实验选项 `--preinstall` 只用于核对启动加载顺序，须配合 `--primary` 和 `--build`。发生中断且已完成重启时，可用原账号与主机指纹调用 `scripts/tahoe_boot_display.py --collect system-service-运行目录名/boot`，其中路径相对于 `artifacts`。该命令会校验文件归属、签名和摘要，撤销项目启动任务及预装插件。常规实机运行不需要此选项。

离线核验不连接客体。下面三项分别验证主屏绘图、WindowServer 的 CPU 表面刷新，以及开机前安装插件时的跨页明细和签名拒绝记录。最后一项的 `plugin_failures` 为匹配的拒载日志条数。

```powershell
& $python -X utf8 scripts/tahoe_surface_mix.py --verify evidence/2026-12-14/primary
& $python -X utf8 scripts/verify_ioaccel_surfaces.py evidence/2026-12-14/ioaccel-flush
& $python -X utf8 scripts/verify_startup_gpu.py evidence/2026-12-14/preinstall
```

[独立启动的前台服务](evidence/2026-12-14/primary-service/stopped.json)运行 65.114 秒，续期 22 次。四个[上游应用](evidence/2026-12-14/primary-service/sessions.json)提交 8,858 次，Apple 原版 [01-primitive](evidence/2026-12-14/primary-service/verification.json)绘制 105 帧。**在终端报告设备就绪后再启动应用。** [本轮对照](evidence/2026-12-14/primary-service/report.json)中，插件安装前已观察设备的进程始终没有枚举到 GPU。新进程能获得主屏和默认设备。[WindowServer 的两次类型 4 请求](evidence/2026-12-14/primary-service/boot/study.json)仍未成功。

在终端提示时认证。默认从当前源码和固定版本的 Reims 编译插件与客体服务。可用 `--build` 指定 artifacts 下已经干净构建并正常停服、与当前宿主哈希一致的目录名。看到系统设备已就绪后，在客体启动应用。默认最多四个并行客户端。可用 `--slots` 指定一到四个位置，`--seconds` 设置运行时长。按 **Q** 正常停服，等待已有客户端退出，核对恢复情况和 `artifacts/system-service-*/stopped.json`。控制器定期续期，失联后自动撤销节点。强制终止宿主进程可能使临时插件留在磁盘，重新启动时脚本拒绝覆盖已经存在的插件目录。

- [42 秒实机运行](evidence/2026-12-14/system-service/stopped.json)中，[提前启动的观察进程](evidence/2026-12-14/system-service/report.json)先后接收 `MTLDeviceWasAdded` 和 `MTLDeviceWasRemoved`。发布 12 秒后启动四个原版 Reims `submit_probe -t 1.5 rate.wait.tiny` 进程，[共 8,709 次提交](evidence/2026-12-14/system-service/sessions.json)，四路均有重叠。随后独立图层应用使用第五个队列编号，VIX 核对三幅 1080p 图像。服务退出时没有遗留驱动客户端。
- [从源码启动后按 Ctrl+C](evidence/2026-12-14/system-service/drain/provider.txt)时仍有一个活跃客户端，等其完成 3,716 次提交后正常回收，但外层 PowerShell 返回 1。[改为按 Q](evidence/2026-12-14/system-service/keyboard/provider.txt)实测在一个活跃客户端完成 11,071 次提交后正常退出，外层返回 0。
- 第十个[冷快照](evidence/2026-12-14/system-service/cold/cold.json)在停服且客体关机后创建，冷启动后四个驱动均与磁盘及 AuxKC 一致。[复测](evidence/2026-12-14/system-service/cold/sessions.json)同时运行上游的提交、同步等待、异步完成回调和调度计时四项，共 8,917 次提交，再用另一个应用绘制三幅 1080p 图像。观察者收到了设备加入和移除通知。该快照保存驱动和客体环境，插件在启动服务时临时安装。

## 两个独立 Metal 进程通过共享表面传递 GPU 图层

在 `d2b1306` 上，[XPC 生产者](guest-metal/SurfaceProducer.mm)和[合成应用](guest-metal/SurfaceMix.mm)分别通过系统 API 获取同一个默认设备，各用一条独立队列。生产者把两张 IOSurface 作为 Metal 颜色附件，在 Windows 实体 GPU 上分别绘制棋盘背景和带透明度的圆。应用把同一对表面当作输入纹理，用 MSL 按像素混合，再呈现到 CAMetalLayer。两个程序只使用系统框架，均未链接项目的传输或设备创建代码。

生产端的 Reims `TEXTURE_FROM_IOSURFACE` 视图使用渲染目标用途。GPU 命令完成后，驱动先取回实际写入的缓冲区、按行距同步到 IOSurface 并解锁，再发布命令完成事件。接收端检查表面的修改序号，只上传变化的图层。应用使用独立的只读视图。当前协议只接受完整、单平面的 BGRA8 或 BGRA8 sRGB，使用相互独立的读取和渲染用途，暂不支持同一视图读写混用。像素仍需跨 VM 回读和重新上传。

| [实机验收](evidence/2026-12-14/gpu-surfaces/verified.json) | 生产者 | 合成应用 |
|---|---:|---:|
| 进程编号 | 17315 | 17314 |
| GPU 队列 | 2 | 1 |
| 提交及绘制 | 5 | 5 |
| 上传字节 | 80 | 3,246,080 |
| 回读字节 | 3,246,080 | 3,246,080 |

[宿主日志](evidence/2026-12-14/gpu-surfaces/host.txt)中两条队列的输入与输出表面编号相互对应。第 3 帧没有修改，生产者没有新增绘制，合成端也没有重新上传。每次实机运行用 VIX 比较五幅 511×317 的完整桌面区域，并逐帧核对去除行填充的 BGRA 摘要。双 GPU 队列、[CPU 生产者对照](evidence/2026-12-14/gpu-surfaces/cpu/verified.json)和[冷启动后双 GPU 队列](evidence/2026-12-14/gpu-surfaces/cold/verified.json)的 809,935 个屏幕像素均与独立参考相同，各次对应 PNG 文件的摘要也相同。

![前景在棋盘背景上按三种透明度混合，来自冷启动后 VIX 实际取样](evidence/2026-12-14/gpu-surfaces/cold/1.png)

```powershell
& $python -X utf8 scripts/tahoe_surface_mix.py --verify evidence/2026-12-14/gpu-surfaces
& $python -X utf8 scripts/tahoe_surface_mix.py --verify evidence/2026-12-14/gpu-surfaces/cold
& $python -X utf8 -u scripts/tahoe_surface_mix.py --user $config.user --host-key $config.host_key
```

实机命令自动建立、验证和关闭系统服务，不能和其他前台服务同时运行。追加 `--cpu-producer` 可执行 CPU 生产者对照。上面两个独立进程均为项目自带的验收程序。它们验证了真实的跨进程图层合成能力。**WindowServer 的系统桌面合成尚未通过**，[冷启动后日志](evidence/2026-12-14/gpu-surfaces/cold/windowserver.json)仍记录对临时插件的平台库验证拒绝。

同版 [launchd 前台服务](evidence/2026-12-14/gpu-surfaces/service/stopped.json)通过[四路原版程序](evidence/2026-12-14/gpu-surfaces/service/sessions.json)的 8,172 次提交及[原版三角形](evidence/2026-12-14/gpu-surfaces/service/verification.json)的 95 次绘制。独立进程看到的[主屏查询](evidence/2026-12-14/gpu-surfaces/service/route.json)仍然为空。普通应用可用系统默认设备的事实无法证明主屏 GPU 关联成功。

同一宿主程序、客体提供程序和 GPU 插件在冷启动后再次通过[旧接口的 24 幅画面及 1080p 同图对照](evidence/2026-12-14/gpu-surfaces/regression/drawable.json)、[两次串行、四路并发及第四路提前退出](evidence/2026-12-14/gpu-surfaces/regression/queues.json)。本轮 op4 和 op9 的回读中位数为 50.116 和 33.905 毫秒，剔除两对预热后，12 对均由 op9 更快完成。[最终检查](evidence/2026-12-14/gpu-surfaces/final.json)确认四个已加载的驱动及辅助内核集合与磁盘一致，未遗留系统任务、临时插件、驱动客户端或发布节点。

## 2026-12-14 跨进程 IOSurface 图层输入

[原生生产进程](guest-metal/SurfaceProducer.mm)用 [Apple 的 IOSurface XPC API](https://developer.apple.com/documentation/iosurface/iosurfacelookupfromxpcobject(_:)) 交付两张共享表面。独立的[应用](guest-metal/SurfaceMix.mm)通过系统默认 Metal 设备创建只读片元纹理，使用 MSL 在实体 GPU 上按透明度混合两个图层，最终呈现在客体桌面。客户端没有加载项目插件的代码。IOSurface 输入支持非多平面 BGRA8 和 BGRA8 sRGB，要求完整表面、着色器读取用途、每幅对齐后最多 16 MiB。插件按[读锁返回的修改序号](https://developer.apple.com/documentation/iosurface/iosurfacelock%28_%3A_%3A%29)更新副本，跳过未改变的表面。网络传输和副本依然存在。

[干净提交 0b572de 的实测](evidence/2026-12-14/surface-mix/verified.json)中，生产者 PID 13528，合成应用 PID 13527。五幅 511×317 图像的 GPU 回读和 VIX 屏幕区域共 809,935 像素均匹配 CPU 参考。IOSurface 原始行距 2,112 字节，传输行距 2,048 字节，每行有效像素 2,044 字节。首帧上传两张，随后只改前景、保持不变、只改背景、只改前景，传输量依次为 1,298,432、649,216、0、649,216、649,216 字节。[后端](evidence/2026-12-14/surface-mix/host.txt)完成 5 次绘制，18 个对象全部回收。此处执行合成的是应用进程。WindowServer 仍有[平台库验证失败](evidence/2026-12-14/surface-mix/service/windowserver.json)。

![两张 IOSurface 的透明度混合，取自 VIX 客体桌面](evidence/2026-12-14/surface-mix/1.png)

可执行 `scripts/tahoe_surface_mix.py --verify evidence/2026-12-14/surface-mix` 离线重算，或用前台服务相同的账号和主机指纹参数执行实机测试，后者独占图形窗口。该版本的[四路启动和设备通知](evidence/2026-12-14/surface-mix/service/report.json)、[原版 01-primitive 三角形](evidence/2026-12-14/surface-mix/service/verification.json)、[桌面和同图复测](evidence/2026-12-14/surface-mix/regression/drawable.json)及[退出回归](evidence/2026-12-14/surface-mix/regression/queues.json)均已保留。

## 2026-12-14 系统服务与显示模式复测

在 `64ce777` 的[系统服务记录](evidence/2026-12-14/launchd/stopped.json)中，提供程序 PID 10793 由 PID 1 启动，运行 UID 为 501。两个套接字的所有者均为 root，模式为 0600，并使用分开的访问控制列表。旧临时目录内没有私人端点。首次检查监听状态时 [SO_ACCEPTCONN 返回错误 42](evidence/2026-12-14/launchd/socket-failure.json)，改为核对类型、地址、对端账号和实际握手。已验证[中途断开和同槽位复用](evidence/2026-12-14/launchd/drain/provider.txt)。

系统服务运行 50.07 秒，[四个原版上游程序](evidence/2026-12-14/launchd/sessions.json)并发完成 9,044 次提交，原版 01-primitive 随后在同一个服务上绘制 96 次。[VIX 核对](evidence/2026-12-14/launchd/verification.json)和原先两轮的误差分布一致。可执行 `scripts/verify_metalcpp_triangle.py evidence/2026-12-14/launchd` 复算。旧的私有接入路径也已用同版二进制重跑[四路及退出回归](evidence/2026-12-14/launchd/regression/queues.json)和[全部 24 幅桌面画面](evidence/2026-12-14/launchd/regression/drawable.json)。

使用客体 VMware Tools 的 `vmware-resolutionSet` 临时切换到 2048×1280，再恢复到 2063×1334。[仅关联 IOKit](evidence/2026-12-14/launchd/modes/iokit.json)和[同时发布 Metal](evidence/2026-12-14/launchd/modes/linked.json)两组都由 VIX 和 [WindowServer 日志](evidence/2026-12-14/launchd/modes/events.json)确认显示模式真正改变。两组中显示系统均未返回主屏 GPU。该实验只覆盖在线更改分辨率。新服务的[主屏查询](evidence/2026-12-14/launchd/route.json)同样为空，[平台库验证失败](evidence/2026-12-14/launchd/windowserver.json)仍存在。全部五条绘制队列都由桌面用户创建，尚无 WindowServer 成功连接的证据。

## 2026-12-14 原版 metal-cpp 实时编译和顶点绘制

[Apple LearnMetalCPP](https://developer.apple.com/metal/LearnMetalCPP.zip) 的 `01-primitive` 用系统默认设备、MetalKit 和运行时 MSL 生成渐变三角形。对照同一个未改动的可执行文件，[初次失败](evidence/2026-12-14/primitive/failed-0/client.txt)发生在创建管线时。接入运行时编译后又遇到[默认顶点描述对象](evidence/2026-12-14/primitive/failed-2/client.txt)的判断错误。Tahoe 即使没有启用布局也会提供对象，现按 31 项实际步长和属性格式判断。

当前持续服务通过 `JKDRAW` 协商。Reims 的 `RgfxCompileOverMetal` 使用系统编译器生成库，设备用编译后的库和应用指定的两个入口名创建渲染管线。应用调用 `didModifyRange:` 时，服务把托管顶点缓冲的指定字节发送给 Windows 后端。新路径限一个库、一个管线、最多 16 KiB 的库创建消息、未启用显式顶点布局的单颜色目标和每个渲染通道一次非索引三角形绘制。尚未支持通用计算、任意材质、间接参数和多管线应用。

在[干净提交 219b49c](evidence/2026-12-14/primitive/report.json)上，测试机执行原版 Makefile 的 `build/01-primitive` 目标，并直接运行生成的应用。[宿主](evidence/2026-12-14/primitive/host.txt)收到 96 字节的两份顶点数据，完成 106 次提交及 106 次绘制。[应用](evidence/2026-12-14/primitive/client.txt)的 106 张静态回读内容相同，18 个远端对象都已释放。用客体 CUA 定位并正常关闭窗口。下图保留来自 VIX 的完整 512×512 客体画面区域。

![原版 01-primitive 客体窗口内容](evidence/2026-12-14/primitive/frame.png)

[独立核对](evidence/2026-12-14/primitive/verification.json)使用像素中心、重心插值、半精度输入输出及 sRGB 转换。去掉窗口圆角所在的 20 像素边缘后，138,734 个背景像素严格相等。84,050 个三角形像素中，71,742 个严格相等，12,308 个的最大通道差为 1。宿主有颜色转换、插值、半精度等精度提示，保留了差异分布。另用[独立前台服务入口](evidence/2026-12-14/primitive/service/stopped.json)重新编译并运行相同应用，完成 88 次绘制。两次 VIX 截图有 152 个像素不同，均位于下方两处圆角，核对区域的每个像素完全一致。两次完整 BGRA 回读摘要也完全一致。可用下列命令重新计算。

```powershell
& '.\artifacts\ssh-env\Scripts\python.exe' -X utf8 scripts/verify_metalcpp_triangle.py evidence/2026-12-14/primitive
& '.\artifacts\ssh-env\Scripts\python.exe' -X utf8 scripts/verify_metalcpp_triangle.py evidence/2026-12-14/primitive/service
```

[同一构建的回归](evidence/2026-12-14/primitive/regression/drawable.json)重新核对全部 24 幅屏幕区域，画面与旧版 op4 相同，另测 28 帧同图读回。去掉前两对预热后，op4 与 op9 的中位数为 43.676 ms 和 32.615 ms。op9 在 12 对中均更快，读回中位数下降 25.3%。不同批次的绝对耗时存在明显波动。此前两条失败程序的系统提示遮挡了[959×539 窗口](evidence/2026-12-14/primitive/regression/obstructed-layer-2.json)和[1080p 窗口](evidence/2026-12-14/primitive/regression/obstructed-layer-3.json)，在客体 CUA 中确认并关闭后重新完成验收。[兼容性回归](evidence/2026-12-14/primitive/regression/queues.json)和[宿主、驱动及介质检查](evidence/2026-12-14/primitive/windows-passed.json)均通过。

[同版显示诊断](evidence/2026-12-14/primitive/service/route.json)显示 IOKit 和默认设备在该进程中的端口同为 8755，注册表编号为 4294970101。显示系统仍返回空加速器端口，主屏 Metal 设备为空。[WindowServer 日志](evidence/2026-12-14/primitive/service/windowserver.json)再次记录了平台库验证失败。[已安装的 Apple 虚拟 GPU 驱动](evidence/2026-12-14/system-service/cold/builtin.json)要求另一种 PCI 设备和配套宿主实现，见 [Apple 的 Paravirtualized Graphics 文档](https://developer.apple.com/documentation/paravirtualizedgraphics/)。

## 2026-12-14 原版 Apple metal-cpp 窗口

从 [Apple 官方示例](https://developer.apple.com/news/?id=yrb1yuf3)下载 [LearnMetalCPP.zip](https://developer.apple.com/metal/LearnMetalCPP.zip)，在项目根目录的 `LearnMetalCPP` 独立 Git 仓库保留原始内容。核对压缩包中全部 126 个文件后，使用原版 Makefile 和 `make build/00-window` 在客体编译。将生成的可执行文件和最小 Info.plist 打包成普通应用，未修改源码或附加驱动。见[来源和依赖摘要](evidence/2026-12-14/metal-cpp/build.json)。

该应用通过系统默认设备和 MTKView 将 512×512 的 sRGB 窗口清为红色。首次运行时驱动[拒绝格式 81](evidence/2026-12-14/metal-cpp/pass-0/client.txt)。允许 sRGB 附件及从单个附件推导渲染尺寸后，[宿主拒绝命令编号](evidence/2026-12-14/metal-cpp/pass-1/host.txt)。MTKView 在创建命令缓冲后才索取 drawable，资源登记可以先于较早编号的命令到达。持续服务现在只对命令保留最近 63 个位置中从未使用的编号，禁止重用已经消费或释放的编号。下一次[图像正确但退出不完整](evidence/2026-12-14/metal-cpp/pass-2/client.txt)，AppKit 退出时仍持有对象。现在仅在进程退出且提交、完成两环均排空时逆序撤销余下远端对象，逐个等待确认，保留本地析构所需上下文。

[最终两次运行](evidence/2026-12-14/metal-cpp/checked.json)分别完成 92 和 415 次 GPU 清屏，未使用绘制管线。每一帧的完整 BGRA 回读摘要都与 CPU 红色参考相符。每次借助客体 CUA 读取窗口边界，VIX 对[首次](evidence/2026-12-14/metal-cpp/pass-3/vix.json)和[再次启动](evidence/2026-12-14/metal-cpp/pass-4/vix.json)各采样三次。屏幕比较限于去除边缘后的中心 472×472 区域，六次共 1,336,704 个像素全部相符。通过正常关闭窗口退出，每次释放 14 个对象，[服务和宿主均正常结束](evidence/2026-12-14/metal-cpp/provider.txt)。这些是重复的纯色清屏，不能证明任意着色器程序已可用。

## 2026-12-14 同一节点同时发布系统 Metal 设备和主屏 IOKit 路径

目录驱动 1.2.0 已通过[客体系统授权](evidence/2026-12-14/metal-display/approved.json)并在[新启动会话加载](evidence/2026-12-14/metal-display/resume.json)。旧版本 1.1.0 第一次停用时，kmutil 返回 71，报告仍被引用。保留磁盘包，正常重启后在绘图程序启动前[重新部署](evidence/2026-12-14/metal-display/deploy.json)，正常停用并提交新版本，使用客体 CUA 完成系统设置确认和重启。

**主屏 Metal 关联验收仍失败。** 在 `--link-display` [联合发布实验](evidence/2026-12-14/metal-display/linked-clients.json)中，主屏 `1535231424` 对应 VMwareFramebuffer `4294968437`。同一进程中，IOKit 查到的端口与系统默认设备的 `acceleratorPort` 完全相同，均解析到注册表项 `4294969339`。但显示系统返回的加速器端口为零，两个独立应用的 `CGDirectDisplayCopyCurrentMetalDevice` 均为空。绘图前后由两个进程分别核实。端口号仅在同一进程内比较。额外的 [Tahoe 诊断程序](guest-metal/DisplayRoute.m)读取 SkyLight 的显示查询结果，未链接到绘图应用。该接口属于具体版本的诊断依据。

同次实验中默认设备上的两种工作负载通过，第三个进程运行原版 [Reims submit_probe](https://github.com/steelbrain/reims-vgpu/blob/d06718de7bf23fa45668bd84c056a1ec6045c893/guest/bundle/tools/submit_probe.m) 的 `rate.wait.tiny`。从 Git 取出未修改的源码，在客体编译。它未附带驱动，直接向系统申请默认设备和队列。[本次 32 次预热加 192 次计量](evidence/2026-12-14/metal-display/upstream.txt)与[宿主 224 次提交](evidence/2026-12-14/metal-display/host.txt)一致。[首次运行](evidence/2026-12-14/metal-display/first.json)另完成了 278 次。范围仅覆盖这项同步填充操作，未证明任意第三方应用兼容。

WindowServer 的 [Library Validation 拒绝](evidence/2026-12-14/metal-display/windowserver.json)仍在。当前没有证据证明它能加载此 GPU 插件或进行 GPU 合成，也没有证据证明只解决签名就足够。程序退出后恢复原始显示属性，撤销临时节点并移除试用插件。关联检查失败时只写入 `linked-clients.json`，不生成 `passed.json`。

## 2026-12-14 系统枚举和无自带插件的应用

在 `c0d9984` 的[实机验收](evidence/2026-12-14/system-metal/passed.json)中，临时安装了前一轮主屏验收的同版 JKIOGPU，并通过有超时的控制连接单独发布 Metal 发现属性。普通的 `iokit` 和 `display` 模式均不设置这些属性。没有修改系统的签名或库验证设置。

- [纯系统 API 客户端](guest-metal/SystemClient.m)只链接系统框架。发布前、期间、撤销后分别运行，设备数为 [0](evidence/2026-12-14/system-metal/control.txt)、[1](evidence/2026-12-14/system-metal/active.txt)、[0](evidence/2026-12-14/system-metal/after.txt)。发布时，`MTLCopyAllDevices` 和 `MTLCreateSystemDefaultDevice` 返回同一编号 4294969464，三次缓冲复制共核对 49,152 字节。
- 另一个[桌面应用](guest-metal/SystemLayer.mm)没有自带插件，通过 `MTLCreateSystemDefaultDevice` 获取设备。[客体日志](evidence/2026-12-14/system-metal/layer/client.txt)与[宿主日志](evidence/2026-12-14/system-metal/host.txt)对应 3 次提交、12 次绘制和 48 块回读。[VIX 桌面区域](evidence/2026-12-14/system-metal/layer/screen.json)共 6,220,800 像素全部相符。这两个应用由本项目编写。
- 本次发布用时 5.2132 秒。系统默认设备可用时，`CGDirectDisplayCopyCurrentMetalDevice` 仍为空。WindowServer PID 保持 203，[系统日志](evidence/2026-12-14/system-metal/windowserver.json)明确记录了对本次 ad hoc 插件的 Library Validation 拒绝。详见 [Apple 的库验证规则](https://developer.apple.com/library/archive/documentation/Security/Conceptual/CodeSigningGuide/Procedures/Procedures.html)。退出后已移除插件和临时节点，驱动客户端为零。

专用验收脚本为 `scripts/tahoe_system_metal.py`。传入账号和主机指纹，并显式选择 `--temporary-system-trial`。默认从源码构建，也可用 `--build` 复用通过校验的构建。实验会临时改变全局设备枚举，有图形会话退出风险，只在专用测试机上进行。报告中 `host_binary_sha256` 对应 Windows 程序，`host_sha256` 对应本次宿主日志。

## 2026-12-14 从主屏找到加速器

`JKVgpuCatalog` 1.1.0 新增 `display` 模式，仅在独占控制连接存续期间给唯一且尚无加速器的 VMwareFramebuffer 设置 `IOAccelTypes` 和 `IOAccelIndex`。路径来自新设备自身，发布前先验证能按路径找到同一个节点。断开时先撤销自己写入的属性，再终止加速器。原有显示驱动、显示模式和显存均保持不变。查找方式参考 [Apple IOKitUser 的 IOAccelFindAccelerator 实现](https://github.com/apple-oss-distributions/IOKitUser/blob/main/graphics.subproj/IOAccelSurfaceControl.c) 和上游 Reims 的 `RgfxAccelTypes.hpp`。

[三组目录实验](evidence/2026-12-14/display-link/catalog.json)中，单纯附加及仅注册 IOKit 都返回 `0xe00002bc`。关联主屏后，独立 Aqua 程序、常驻观察进程及[绘图进程](evidence/2026-12-14/display-link/catalog/display/client.txt)从同一主屏 framebuffer 找到同一个加速器，返回成功且索引为 0。绘图程序从该端口完成 1,327 次提交。撤销后恢复原始查找结果。[直接走主屏端口的画面验收](evidence/2026-12-14/display-link/display.json)在另一次发布期间复现了 24 幅 VIX 画面和同图回读，GPU 插件仍由绘图程序携带。该模式未设置 Metal 插件属性，独立程序的系统设备列表为空，[主屏 Metal 查询](https://developer.apple.com/documentation/metal/getting-the-gpu-that-drives-a-views-display)也仍返回空。

使用 `scripts/tahoe_catalog.py` 和 `scripts/tahoe_drawable.py --mode display` 分别复测，账号和主机指纹参数同下。首次三组运行在最后一个快速枚举进程上遇到 `open -W` 的 kevent 竞争，[当时的服务记录](evidence/2026-12-14/display-link/failed-open-provider.txt)止于就绪。改用独占输出文件并按 PID 确认退出后，完整重跑通过。

## 2026-12-14 大图层和单请求回读

源码 `23ddade` 的[显示及计时记录](evidence/2026-12-14/wide-op9/display.json)、[兼容性回归](evidence/2026-12-14/wide-op9/regression.json)和[宿主检查](evidence/2026-12-14/wide-op9/windows.json)均来自干净工作区。两次在 Mac 上独立构建的同名二进制摘要一致，WindowServer PID 保持 203。VIX 实际桌面区域的 24 幅画面共 16,329,438 像素，每帧都与 CPU 参考图相符。屏幕 RGB 和回读 BGRA 摘要也分别匹配[旧 op4 的全部 24 幅结果](evidence/2026-12-14/wide-op4/display.json)。

| 纹理 | 屏幕区域 | 帧数 | 每帧回读字节，含行填充 | 请求与回复 |
|---|---|---:|---:|---|
| 128×128 | 256×256 | 两组各 6 | 65,536 | op4 一次，1 块 |
| 959×539 | 959×539 | 6 | 2,069,760 | op9 一次，4 块，尾块 496,896 字节 |
| 1920×1080 | 1920×1080 | 6 | 8,294,400 | op9 一次，16 块，尾块 430,080 字节 |

大图层在应用私有映射中最多占四个 16 MiB 槽，普通缓冲仍限 64 KiB。持续服务通过 `JKWIDE` 版本 2 协商，384 KiB 驱动窗口保持原分段。op9 仅允许从零偏移读取完整大图层，按 512 KiB 划分回复，各块独立检查序号和长度。[中途断连](evidence/2026-12-14/wide-op9/display/drain/provider.txt)实测在首块后退出，服务排空 16 块并取消本队列，下一代编号 5 在同一位置完成非整块回读。

[同图计时](evidence/2026-12-14/wide-op9/display/comparison/client.txt)每四帧依次采用 op4、op9、op9、op4，两帧一图。28 帧分别校验像素摘要，共 112 次绘制、238 个请求、448 个回复块。去掉开头两对预热后，12 对的回读中位数为 op4 48.349 ms、op9 33.087 ms，降低 31.6%，12 对均由 op9 更快完成。计时仅涵盖发起回读到收齐数据。此组不做 VIX 采样，不由此推算帧率。[25 ms 间隔的早期失败](evidence/2026-12-14/wide-op9/failed-25ms/comparison/client.txt)出现第三张 IOSurface。保留严格的双缓冲检查，改为每帧在计时范围外处理窗口事件 250 ms，尚未证明高频呈现时始终只有两张表面。

复测使用 `scripts/tahoe_drawable.py` 和 `scripts/tahoe_provider.py --sessions 2 --parallel-sessions 4`，均按交接文档传入测试账号和主机指纹。两次串行、四路并发和[第 4 路在第 64 次完成后退出](evidence/2026-12-14/wide-op9/regression/parallel/abandon/provider.txt)通过，余下三路均继续提交并独立回收。

## 2026-12-13 设备发现与系统插件实测

在 Intel macOS Tahoe 26.7.3 上，通用 IOKit 客户端已经能在测试期间发现本项目发布的 `IOAccelerator`。独立绘图应用可以经这个端口、Apple `IOGPUMetalDevice` 基类和自带的 JKIOGPU 插件使用 Windows GPU。**系统默认 Metal 设备仍为空，WindowServer 未获得 GPU 合成加速。**

### 已验证的系统匹配

[JKVgpuCatalog](guest-macos/kernel/JKVgpuCatalog/Catalog.cpp) 是单独安装并经系统批准的控制驱动。重启后已加载 UUID 为 `51178509-258F-3F7C-B759-84B6D8A436FC`，与磁盘和辅助内核集合一致。原有三个驱动保留。本次启动的控制服务编号为 `0x1000004aa`，既有 JKVgpuMetal 后端编号为 `0x1000004ab`。控制服务启动时不发布加速器。普通用户直接申请发布被拒绝，管理员测试程序持有控制连接期间才会创建临时节点。

在 `5319b76` 的干净检出上，[独立枚举程序](guest-metal/Discovery.m)从图形会话查询设备，另一个持续运行的进程观察匹配和撤销通知。枚举程序不包含项目的设备插件，也不调用 IOServiceOpen。绘制进程单独加载自己的插件。

| 测量项目 | 只附加节点 | 调用 registerService |
|---|---|---|
| 临时设备编号 | `0x100000a1e` | `0x100000a27` |
| 独立桌面枚举程序 PID | 3353 | 3379 |
| 通用 IOAccelerator 匹配到的项目设备 | 0 | 1 |
| 持续观察程序收到的通知 | terminated | match、terminated |
| Metal 枚举、默认设备、主显示器 GPU | 均为空 | 均为空 |
| 自带插件的绘图进程 PID | 3355 | 3381 |
| Apple 设备限制初始化 | 通过 | 通过 |
| GPU 提交与绘制 | 1,327 次提交，512 次绘制 | 1,327 次提交，512 次绘制 |

在注册模式下，绘图程序通过 `IOServiceMatching("IOAccelerator")` 找到端口。设备 API 返回新发布的编号，图形传输仍连接父节点的端点。两组展开请求和 IOSurface 摘要都与前期独立对照一致。最终复测期间 WindowServer 的 PID 保持 1650，显示器为 2063×1334，由 VMwareFramebuffer 驱动。测试结束后没有残留的发布节点、通信文件、测试进程或驱动客户端。

### 全局发布失败与恢复

早先的一次实验临时放置了项目的本地 ad hoc 签名插件，并发布了带 Metal 插件属性的节点。测试机的图形会话重启了，WindowServer 的 PID 从 203 变为 1650，macOS 启动会话未变。插件已删除，临时加速器已撤销，桌面恢复。该配置没有写入启动流程。保留的[诊断记录](evidence/2026-12-13/catalog/plugin-failure.json)显示了两个不同的问题。

- WindowServer 尝试加载项目插件时，内核记录了 Library Validation 拒绝。该进程属于平台二进制，插件没有平台签名。日志还记录了主显示器下线。未找到此次 WindowServer 自身的崩溃栈，无法仅凭这些日志证明重启的全部原因。当前测试账号下没有查到有效的本地代码签名身份。驱动的系统批准与用户态插件的加载条件要分别验证。可参考 [Apple 的库验证说明](https://developer.apple.com/library/archive/documentation/Security/Conceptual/CodeSigningGuide/Procedures/Procedures.html)。
- 普通枚举进程的崩溃报告确认插件已进入该进程，调用栈包含 `_mtlIOAccelDeviceMatched`、`MTLAddDevice`、`-[_MTLDevice initLimits]` 和未识别方法异常。单独调用同一初始化方法时复现了 `featureProfile` 缺失。插件现按锁定版 Reims 的 `RgfxFeatureProfile.hpp` 选择 Intel 客体配置，实测值为 10002。两个独立端口均通过了修复后的初始化和绘制。没有再次全局发布，无法据此推断系统已能完成自动加载。

这里只将[系统 Metal 设备列表和通知](https://developer.apple.com/documentation/metal/mtlcopyalldeviceswithobserver)及主显示器 GPU 查询作为系统发现证据。应用自行载入插件的绘制成功单独记录。

### 复测方式

已安装并批准目录控制驱动时，运行以下命令。脚本从终端读取测试机本地账号密码，对两个临时设备执行受限的管理操作。验收程序只提供附加和 IOKit 注册两种方式，不写入系统 GPU 插件目录。已装控制驱动仍保留供后续研究的管理员接口。

```powershell
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_catalog.py --user "$GuestUser" --host-key "$ExpectedHostKey"
```

首次复测中 Launch Services 提前返回，采集到的[应用日志](evidence/2026-12-13/catalog/early-read-client.txt)截止于队列创建，[服务日志](evidence/2026-12-13/catalog/early-read-provider.txt)却显示绘制进程仍在提交。现在会等待应用写完工作和退出记录，再检查客体与宿主计数。

[驱动安装](evidence/2026-12-13/catalog/install.json) · [重启后驱动状态](evidence/2026-12-13/catalog/driver.json) · [系统发现与绘制](evidence/2026-12-13/catalog/catalog.json) · [注册后应用日志](evidence/2026-12-13/catalog/iokit-client.txt) · [服务清理](evidence/2026-12-13/catalog/cleanup.json) · [Windows 构建](evidence/2026-12-13/catalog/windows.json)

## 持续服务与空闲队列复用

在 `a084116` 的干净检出上，Tahoe 26.7.3 已能按应用启停复用同一个驱动窗口和同一条 VMnet8 连接。前台服务支持一至四个并发位置，启动时无需预先指定总共会运行多少个应用。Windows 在首次收到实际请求时创建对应的 Reims 上下文，应用退出后释放该上下文，保留工作线程。测试结束时已停止服务并清理临时程序。此次未更新内核扩展或重启虚拟机。

### 两个位置接入八个应用

正式测试中，客体服务 PID 为 7794，Windows 后端 PID 为 29756。连接期间只使用一个 384 KiB 的驱动窗口。下表按接入顺序列出八个队列。每次复用时编号加四，物理分段保持不变。

| 编号 | macOS PID | 分段 | 实测结果 |
|---:|---:|---:|---|
| 1 | 7796 | 0 | 完成 64 条命令后保留资源等待，等编号 2、6、10 退出后继续，总计完成 1,327 条 |
| 2 | 7797 | 1 | 与编号 1 同时持有队列，正常完成 1,327 条 |
| 6 | 7801 | 1 | 主动跳过清理退出，服务独立回收该上下文 |
| 10 | 7803 | 1 | 复用刚取消的位置，正常完成 1,327 条 |
| 5 | 7807 | 0 | 经过 96.013 秒空闲后用原连接继续绘制 |
| 9 | 7809 | 0 | 更换绘制种子，正常完成 1,327 条 |
| 13 | 7811 | 0 | 长队列连续复制 2,816 次，回读 34,603,008 字节 |
| 17 | 7812 | 0 | 服务撤销新连接入口后继续提交，正常结束后才释放驱动窗口 |

两个位置同时占用期间，另一个只读进程仍能获取 GPU 名称和能力，申请新队列在 731 µs 内返回空值。空闲期间观察到四次相同的 TCP 端口和进程启动时间，服务两端确认了 9 次心跳。编号 17 持有队列时发出停止请求，新创建设备在 2.405 ms 内返回空值。随后原应用从第 64 条命令处继续执行，完成余下 1,263 条命令。已接入队列清理完成后服务才退出。日志中的 after_cancel 从编号 6 的取消确认时开始累计。

六个完整绘制进程各完成 1,327 条命令和 512 次绘制。Windows 实时计算展开后的请求摘要，客体执行像素与完成回调检查，IOSurface 摘要和命令摘要分别与[上一版独立对照](evidence/2026-12-13/multiplex/multiplex.json)中的对应种子一致。持续模式不保留所有原始回读字节。命令行工具的前台启动和正常退出路径另外使用四个并发位置配置、一个绘制应用验证。

长队列[首次开发测试](evidence/2026-12-13/live/first-long-failure.json)报出“Metal 命令头错误”。检查发现短测试协议将命令总数限制为 2,048。新增边界测试验证旧模式拒绝第 2,049 条，持续模式接收并拒绝重复提交。修复后的编号 13 共收发 8,471 个协议帧，逻辑请求 35,132,855 字节、应答 34,752,710 字节。每条复制 12,288 字节并检查回调、目标内容和次序。汇总 SHA-256 为 `4acfc2b9599733c279917368c244837facb6df522ef403ec415bd57c827180f3`，和 Windows 端独立重算值相同。

### 桌面显示和兼容性回归

在同一次启动的已解锁桌面，另开一组持续服务，使用相同二进制文件将两个独立的应用依次接入同一分段。客体 PID 分别为 8022 和 8033，队列编号为 1 和 5，种子为 36 和 53。两个应用使用同一条 VMnet8 连接，分别完成 1,327 条命令和 512 次绘制。

[Workstation VIX 屏幕核对](scripts/vm_screen.py)分别采样每个应用的第 96、117、138、159 帧和第 31 轮四图层画面。八张 256×256 画面和两张 256×192 画面共 622,592 个像素均与独立的 CPU 计算结果一致。十幅画面的摘要均不同。截图只在内存中核对，报告记录区域、尺寸、表面编号和 RGB 摘要。应用仍经 IOSurface 和现有桌面显示路径输出，不能据此判断 WindowServer 自身使用了物理 GPU。

同版程序也复测了原有两次串行接入、四进程并发和第四路提前退出。此前的固定组模式仍使用原有请求上限和逐字节回读检查。

[桌面显示结果](evidence/2026-12-13/live/display.json) · [屏幕测试使用的连接](evidence/2026-12-13/live/display-service.txt) · [串行及并发兼容性](evidence/2026-12-13/live/prior-modes.json)

### 启动与验收

在完成下方环境准备后，`check` 会编译应用并运行满载、复用、空闲、长队列、正常退出和前台启动测试。将最后一个参数换为 `serve` 可在终端中保持服务运行，启动后会显示临时测试应用的 macOS 路径。按 Ctrl+C 请求停止接入，等待已打开的应用结束后清理临时目录。服务不会登记为开机启动项。

```powershell
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_live.py --user "$GuestUser" --host-key "$ExpectedHostKey" check
```

当前客体仍由 VMwareFramebuffer 显示。持续服务验收的系统 Metal 枚举前后均为空。应用需显式载入 JKIOGPU 插件，尚未实现全系统发现或 WindowServer 合成。整个 Windows 后端断开或遇到致命协议错误时可能需要重启服务。

[持续服务报告](evidence/2026-12-13/live/live.json) · [队列交接](evidence/2026-12-13/live/service.txt) · [长队列日志](evidence/2026-12-13/live/queue-13.txt) · [空闲期间的连接](evidence/2026-12-13/live/connection.json) · [退出时的设备状态](evidence/2026-12-13/live/topology.json) · [Windows 构建](evidence/2026-12-13/live/windows.json) · [协议与限制](VMware-vGPU-transport.md#7-持续服务与队列复用)

## 四进程并行绘制与独立回收

在 `0172967` 的干净检出上，四个 Tahoe 应用能同时持有工作队列，并通过同一条 VMnet8 连接向 Windows 的 RTX 4060 Laptop GPU 提交工作。四个进程运行同一测试程序，各自使用不同的图像数据。测试在当前已批准的三个内核扩展上完成，未更新驱动。客体当时已锁屏，验证的是离屏绘制和读回。系统仍由 VMwareFramebuffer 显示，Metal 没有自动发现设备。

### 同一连接上的四条队列

[客体服务](guest-metal/Multiplex.hpp)持有一个 384 KiB 的 IOKit 映射，分成四段，每段 96 KiB。应用各自保有进程内的私有提交和完成环，驱动窗口只映射到服务进程。服务按本地连接选择分段，Windows 侧通过队列号和序号分派给四个独立的 Reims 工作线程。各线程独立创建和释放上下文。测试中客体服务 PID 为 6159，Windows 后端 PID 为 24380。四个应用激活前后均观察到同一驱动客户端，峰值有四个未收回应答的请求。

| 队列 | 应用 PID | 种子 | 分段起点（字节） | 与其他活动队列重叠的提交包 | GPU 回读 SHA-256 前 12 位 |
|---|---:|---:|---:|---:|---|
| 1 | 6162 | 36 | 0 | 699 | `462ed3790725` |
| 2 | 6164 | 53 | 98,304 | 712 | `bff877d31791` |
| 3 | 6166 | 70 | 196,608 | 708 | `bca80b3684f8` |
| 4 | 6168 | 87 | 294,912 | 673 | `108e77496640` |

每个提交包可含多条命令。每个进程都完成 1,327 条命令和 512 次绘制，创建并释放 31 个资源。四个种子分别在新的独立上下文中逐条执行对照。展开批次后的请求、缓冲回读、纹理和 IOSurface、绘制、驻留图像、去除时间的完成事件均与各自的对照一致。四个管线标识唯一，并核对了应用和宿主收到的值。分段尾部的检查字节没有变化。

本轮完整并行组耗时 9.294 秒，计时从发起第一个应用到所有应用退出并取回日志，不含事前构建设备和能力查询。根据 6,710 个应答及各队列记录，算得 TCP 应用层上行 10,220,491 字节、下行 104,777,784 字节，包含协议帧头。详见[传输实现及计数口径](VMware-vGPU-transport.md#6-tahoe-2673-上的实际并行传输)。这组核验包含大量回读，未测桌面帧率或物理 GPU 上的并行执行占比。

### 中途退出

另起四个应用，让第四个应用完成 32 轮填充和复制后直接退出，留下存活资源并跳过退出回调。Windows 核对了前 64 条命令的回读，销毁对应设备后单独确认取消。其余三条队列在取消确认后依次又发出 591、623、634 个提交包，各自完整完成 1,327 条命令和 512 次绘制。故障组的退出顺序为 4、1、2、3。服务结束后 JKVgpuClient、JKMetalInfoClient 和本地套接字均已清理。

首次开发测试为每个应用另开了 SFTP 通道，四个应用就绪后，额外的 IORegistry 检查遇到 SSH `ChannelException(2, 'Connect failed')`，验收脚本随即关闭了该组连接。改为共用一个 SFTP 通道并只锁定日志文件操作，SSH 服务配置保持原样。正式运行的 GPU 数据经 VMnet 传送。

### 复测

在下面的多进程环境准备完成后，运行以下命令可依次测串行兼容、四路并发、每个种子的独立对照和单个客户端中途退出。

```powershell
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_provider.py --user "$GuestUser" --host-key "$ExpectedHostKey" --sessions 4 --parallel
```

旧端口应用、配置端点的 IOGPU 应用、内存窗口、桥接窗口和旧加速器窗口均用本轮二进制复测通过。详见[五条兼容路径报告](evidence/2026-12-13/multiplex/regression.json)。

当前一组支持两到四个应用，每个应用一个工作队列，队列数在握手时确定。未实现长期运行时的队列复用、后端整体失联后的恢复和系统级 Metal 插件发现。原有的单队列路径仍保留用于对照。

[完整报告](evidence/2026-12-13/multiplex/multiplex.json) · [客体分派记录](evidence/2026-12-13/multiplex/normal-provider.txt) · [Windows 线程记录](evidence/2026-12-13/multiplex/normal-host.txt) · [取消与继续提交](evidence/2026-12-13/multiplex/abandon-provider.txt) · [提前退出的应用](evidence/2026-12-13/multiplex/abandon-app-4.txt) · [显示与驱动状态](evidence/2026-12-13/multiplex/topology.json) · [Windows 构建](evidence/2026-12-13/multiplex/windows.json)

## 多进程查询设备和连续绘制

在 `0a85656` 的干净检出上，Tahoe 26.7.3 的四个独立绘制进程先后复用了同一条 VMnet8 连接。另有两个进程分别在首个绘制进程启动前和其队列工作期间取得了 Metal 设备，均持有到四个绘制进程退出。应用包及插件的文件摘要在测试前后相同，无 `JKEndpoint.plist`。应用仍显式加载自己的插件。这轮在锁屏状态进行离屏验收，桌面实拍结果见下方早期版本记录。

### 创建和释放

1. [Windows 后端](src/vmnet.rs)在一个进程内逐次创建 Reims 图形上下文。[客体服务](guest-metal/Provider.cpp)核对 JKVgpuMetal 节点，从 Windows 预取 11,688 字节的真实 GPU 能力页，校验后才在当前用户的临时目录开放本地连接。应用无需知道 VMnet 地址。SSH 负责部署、启动和收集验收记录。Windows 主动连接到已核对租约的客体，图形数据走 VMnet8 TCP，未加密，仅用于这台测试机的私有网络。
2. [JKIOGPUDevice](guest-metal/Device.mm)先调用 Apple 的 `initWithAcceleratorPort:`。只读查询取得设备名、线程组上限和其他能力，不占用 384 KiB 的独占窗口。第一次创建命令队列时才映射窗口，重新核对后端能力页。在这个早期版本中，仅只读查询可以和一个工作队列并发，多个绘图进程需依次使用队列。
3. 每次应用退出时，插件完成队列清理，服务核对结束回执，Windows 释放当前图形上下文。测试服务随最后一次会话退出，未添加开机启动项。传输仍有逐次应答、拷贝和验收采集开销。命令运行期间的后端故障恢复和长时间空闲尚未覆盖。

### 实机结果

Windows 后端 PID 为 44384，客体服务 PID 为 4525，首个应用开始提交后服务仍完成了一次并行查询。各次绘制的线程组上限为 1024×1024×64，设备名为 NVIDIA GeForce RTX 4060 Laptop GPU。下表计时只覆盖应用中设备初始化的调用。

| 客体进程 | 用途 | 设备初始化 | 提交 | 绘制 | 创建和释放的资源 |
|---|---|---:|---:|---:|---:|
| 4527 | 队列空闲时查询 | 3.502 ms | 0 | 0 | 0 |
| 4530 | 队列工作时查询 | 3.730 ms | 0 | 0 | 0 |
| 4529 | 第一次绘制 | 6.888 ms | 1,327 | 512 | 31 |
| 4533 | 第二次绘制 | 8.179 ms | 1,327 | 512 | 31 |
| 4536 | 第三次绘制 | 9.218 ms | 1,327 | 512 | 31 |
| 4539 | 第四次绘制 | 10.137 ms | 1,327 | 512 | 31 |

四次共提交 5,308 条命令、绘制 2,048 次。每次回传 26,174,316 字节，展开批次的请求、CPU 重建的像素、IOSurface 逐行摘要及 GPU 读回均与同版逐条对照一致。读回 SHA-256 为 `462ed37907251f87bb9f2be1d1c69a8947c4eb783ad054abf6078200812ea507`。旧端口应用、带配置的 IOGPU 应用、内存窗口、桥接窗口和旧加速器窗口也逐一复测。宿主日志仍有颜色转换精度提示，当前样例未观察到像素差异。

开发时两次事件摘要不相同。[首次逐字段对比](evidence/2026-12-13/provider/first-difference.json)显示，去掉各次完成事件的时间戳后，1,327 次完成记录相同。唯一差异在独立的 80 字节管线反射中，偏移 32 的 `unique_identifier` 从 1 变为 2。验收保留原始事件摘要，单独检查宿主标识与插件接收值相等且依次为 1、2、3、4。只有跨会话验证时才将此字段换为首个标识来复算第二份摘要。既有的单会话比较保持原规则。

能力页缺末字节时服务未开放本地连接。完整能力页就绪后断开测试连接，服务也撤销了监听。观测到两次退出分别耗时 1.99 和 2.13 ms，依据为有无就绪记录、退出码及随后的实际设备调用。两次断开均发生在创建工作队列之前。早先持有设备的两个查询进程在四次绘制结束后尝试创建队列，分别在 508 和 493 µs 内返回 nil。退出后本地套接字、窗口客户端和信息客户端均已清理。

### 系统集成边界

本次启动中，IORegistry 树能找到 `IOResources → JKVgpuBridge → JKVgpuMetal`，该节点处于活动状态，未注册。VMwareFramebuffer 位于另一条 `IOPCIDevice → VMwareGfx → VMwareFramebuffer` 分支。按 AppleGraphicsDeviceControl 查询只找到 IOResources 下的 AppleGPUWrangler。46 个 PCI 节点中显示设备为 `15ad:0405`，未找到上游 Reims 所匹配的 `1234:5247`。独立进程在测试前、每次就绪时和结束后共六次调用系统接口，`IOServiceGetMatchingServices` 对 IOAccelerator、IOGPU、JKVgpuMetal 的返回数量均为 0，`MTLCopyAllDevices` 为空，默认设备为空。后续的四进程版本已支持并发提交，系统发现、显示设备关联和实际桌面合成仍待解决。

### 复测多进程

已安装并批准三个驱动的 Tahoe 测试机需要保持登录和 SSH 可用。以下步骤不更改内核扩展。命令行从终端读取测试机本地账号的密码。

```powershell
& ".\scripts\build-guest.ps1" -Ssh
& ".\scripts\verify.ps1" -CheckRunningTahoe -CheckDisplay
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_provider.py --user "$GuestUser" --host-key "$ExpectedHostKey" --sessions 4
```

[多进程验收](evidence/2026-12-13/provider/provider.json) · [客体服务](evidence/2026-12-13/provider/provider.txt) · [宿主原始日志](evidence/2026-12-13/provider/host.txt) · [绘制中查询](evidence/2026-12-13/provider/busy.txt) · [首次应用](evidence/2026-12-13/provider/app-1.txt) · [兼容性回归](evidence/2026-12-13/provider/regression.json) · [注册表与显示设备](evidence/2026-12-13/provider/topology.json) · [Windows 构建](evidence/2026-12-13/provider/windows.json)

## Apple 设备基类初始化与新节点实机验收

在 `21ccfa4` 的干净检出上，独立应用通过已批准的 JKVgpuMetal 节点创建了继承自 Apple `IOGPUMetalDevice` 的 `JKIOGPUDevice`。插件通过 `[super initWithAcceleratorPort:port]` 获取父类初始化结果。新旧两个加速器均处于活动状态，未调用 `registerService` 或向系统发布图形插件。开发应用仍需显式加载自己的 bundle 和临时端点配置。Aqua 中的 `MTLCopyAllDevices()` 仍返回 0，显示由 VMwareFramebuffer 驱动，系统默认设备和 WindowServer 加速仍待实现。

### 设备接口与对照

本次冷启动的桥接服务编号为 `0x10000049c`，旧加速器是 `0x1000004c1`，新节点是 `0x1000004c2`。这些编号只属于本次启动。三个驱动的已加载 UUID、磁盘包和辅助内核集合均已核对，JKVgpuMetal 1.0.0 的 UUID 为 `6757E0E7-D9B7-3C6C-AD97-D169B3B30F9E`。批准前后保留了两个冷快照，分别为 `Tahoe-26.7.3-Accelerator-Verified-Cold-20261213-2035` 和 `Tahoe-26.7.3-Metal-Approved-Cold-20261213-2040`。

[新内核扩展](guest-macos/kernel/JKVgpuMetal/Metal.cpp)使用单独的匹配类别附加到 JKVgpuBridge。类型 5 客户端只按锁定版上游 `RgfxIOGPUReplies.hpp` 的规则回复初始化查询。配置中专用显存为 0，当前共享窗口为 393,216 字节。实际物理 GPU 信息随后从 Windows 后端读取。构建测试用独立的字节数组检查应答，224 个组合中接受 2 个，拒绝其余 222 个。实机通过 IOConnectCallStructMethod 验证设备信息 536 字节、配置 64 字节，长度与内容均相符。

| 同一台 Tahoe 上的调用 | 旧 JKVgpuAccelerator 节点 | 新 JKVgpuMetal 节点 |
|---|---|---|
| JKIOGPUDevice 调用 Apple 父类初始化 | 返回 nil | 成功，设备 API 编号等于注册表编号 |
| 原版 Reims 的 `RgfxMetalDevice` | 日志显示父类初始化拒绝 | 进入下一步，打开 RGFX 客户端 `0x52474658` 时返回 `0xe00002c7` |
| 本项目的窗口连接 `0x4a4b0001` | 成功 | 成功 |

新插件通过 [Device.mm](guest-metal/Device.mm) 构建，使用上游声明的 MTLDeviceSPI。初版因缺少该协议在 Apple 初始化方法中触发断言。现已实现声明中的能力查询，不支持的计算管线显式报错，尚未实现通过旧式 IOAccel 表面创建纹理。原版 Reims 使用的整套 RGFX 内核接口仍不受支持。

### 回归和退出检查

本次种子为 36。双进程、内存窗口、桥接端口、旧加速器端口、普通独立应用、旧端口应用和 IOGPU 端口应用七种路径各完成 1,327 条命令、512 次三角形绘制。展开请求均为 2,533,855 字节，SHA-256 为 `7642efbbcac4d3350f664cc7fb510a614db105bba30039aa553aefc85ade4662`。每条路径回传 26,174,316 字节。GPU 读回、设备能力、管线反射和去时间戳完成事件均已比较。四条显示路径分别核对了四张 256×256 单图层画面及一张 256×192 四图层画面。独立的 309 帧图像回归也已通过。

- 原来的启动日志校验未找到 JKVgpuMetal 标记。缺失原因未确定，报告保留 `startup_marker=false`。加速器改为核对父子关系、类名、扩展包标识、窗口属性、端口编号及验收前后状态。用户态实际打开的节点编号必须和该检查一致。
- 首次绘制虽然通过了所有像素检查，但设备在自动释放池排空后仍存活，退出时宿主提前读到 EOF。增加等待也未触发析构。新插件在正常进程退出时通过弱引用收尾，已析构的设备不重复关闭。本次实测 `released=0` 和 `closed_by=exit` 表示设备对象在应用检查时仍然存活，31 个资源均在进程退出阶段归还，回执和映射关闭均已验证。结束后 IORegistry 中没有残留 JKVgpuClient 或 JKMetalInfoClient。此项没有证明长驻进程内的设备对象可随时析构。
- 四组逐条和批量计时使用旧加速器的标准流路径。新 IOGPU 子类使用独立应用直连，单次结果不参与这四组对照，不能据此推算桌面帧率。

### 复测

已安装驱动时使用 `resume`，该模式会追加新旧节点的对照和 IOGPU 独立应用测试。需要已登录且未锁屏的图形会话。单独检查原版插件时使用已验证的 Reims.bundle 所在目录。

```powershell
$python = ".\artifacts\ssh-env\Scripts\python.exe"
& $python -X utf8 -u scripts/tahoe_driver.py --user "$GuestUser" --host-key "$ExpectedHostKey" resume --driver metal --regress --batch-pairs 4
& $python -X utf8 -u scripts/tahoe_port.py --user "$GuestUser" --host-key "$ExpectedHostKey" --metal-build ".\artifacts\tahoe-metal-20261213-205500-541620" --metal
```

[新插件日志](evidence/2026-12-13/iogpu/iogpu.txt) · [旧节点对照](evidence/2026-12-13/iogpu/old-base.txt) · [上游接口实测](evidence/2026-12-13/iogpu/upstream-metal.json) · [全量报告](evidence/2026-12-13/iogpu/metal.json) · [驱动验收](evidence/2026-12-13/iogpu/driver.json) · [初次退出问题](evidence/2026-12-13/iogpu/first-close-failure.txt) · [启动标记缺失](evidence/2026-12-13/iogpu/first-missing-marker.json) · [内核连接关闭](evidence/2026-12-13/iogpu/closed.json) · [系统枚举](evidence/2026-12-13/iogpu/graphics.json)

## 从加速器端口创建设备

在 `ba89bc5` 的干净构建中，[独立端口应用](guest-metal/PortApp.mm)查找已加载的 JKVgpuAccelerator 子节点，显式加载私有的 JKWindow.bundle，并且只向 `initWithAcceleratorPort:` 传入该端口。应用在初始化返回后即释放端口引用，后续使用 `id<MTLDevice>`。端口应用和原有测试程序链接同一个 [Metal 绘制工作负载](guest-metal/Queue.mm)。构建脚本核对端口应用的 Mach-O，检查其中有初始化入口且没有专用会话工厂、会话种子和手工结束方法，也没有直接连接后端或映射内存的入口。

这是应用私有的端口初始化路径。封装工具将本次启动的加速器编号、客体和宿主地址写入临时插件的 JKEndpoint.plist。测试种子放在应用的 Info.plist。应用没有收到连接命令行参数，也没有调用 `newDeviceAtAddress:host:accelerator:`。插件本身仍需通过 VMnet8 接入 Windows 后端。加速器路径上，`device.registryID` 现在与客体注册表编号 `0x1000004b7` 相同，宿主 GPU 标识仍保存在能力页。

| 同一次启动的检查 | 结果 |
|---|---|
| 端点配置缺失、注册表编号过期 | 均返回 nil，未建立网络连接 |
| 握手时断开、能力页截断、能力内容无效 | 均返回 nil，应用以 0 退出，随后同一节点可再打开 |
| 端口应用的正常路径 | 1,327 次调度和完成、512 次绘制、31 个资源对象全部释放。ARC 释放最后一个设备引用后，插件自行关闭连接，应用的弱引用归零 |
| IORegistry 运行及结束采样 | 测试运行期间可见 JKVgpuClient 子节点。回归结束后该节点消失，桥接与加速器两个服务的编号保持不变 |
| 对照结果 | 双进程、内存窗口、桥接端口、加速器端口、原独立应用和新端口应用六种路径的展开请求、事件及读回一致。三种显示路径均通过四张单图层和一张四图层屏幕比对 |

测试脚本仅处理握手失败的安全退出，已经提交命令后的链路中断仍可能导致实验进程退出。当前物理 GPU 为 NVIDIA GeForce RTX 4060 Laptop GPU，测试种子 85，启动会话与获批后的首次验收相同，未更换内核扩展。

### 与原版插件的差异

锁定版本的 `guest/kext/src/RgfxAccelerator.hpp` 将 IOGPU 设备客户端类型定义为 5，`RgfxIOGPUReplies.hpp` 记录了基类建立设备时的两种查询及应答布局。实际向本项目节点打开类型 5 和原版 RGFX 类型 `0x52474658` 都得到 `kIOReturnUnsupported`。类型 5 是一项已确认的接口差异。原版插件的日志仍停在父类初始化失败，尚无实机证据证明只实现类型 5 就足够。JK 端口在检查前后均能打开。系统仍返回 0 个 Metal 设备。

使用下方加速器验收命令即可包含端口应用和五个失败场景。上游插件对照使用 `scripts/tahoe_port.py`，当前脚本会从锁定版本源码提取设备类型。

[端口应用实测](evidence/2026-12-13/port-device/port-client.txt) · [宿主回执](evidence/2026-12-13/port-device/port-host.txt) · [完整对照与失败场景](evidence/2026-12-13/port-device/metal.json) · [使用中的连接](evidence/2026-12-13/port-device/attached.json) · [结束后的连接](evidence/2026-12-13/port-device/closed.json) · [原版初始化结果](evidence/2026-12-13/port-device/upstream.json) · [驱动](evidence/2026-12-13/port-device/driver.json) · [系统设备枚举](evidence/2026-12-13/port-device/graphics.json) · [构建清单](evidence/2026-12-13/port-device/windows.json)

## 新加速器端口实机验收

2026 年 12 月 13 日，用户批准 JKVgpuAccelerator 1.0.0 后，核实辅助内核集合已包含目标版本。使用 vmrun 正常关机，创建不含运行内存的冷快照 `Tahoe-26.7.3-Accelerator-Approved-Cold-20261213-1956` 后在 Workstation 控制台启动。新启动会话为 `622971B6-30EC-4522-99D0-EA7BD2EF8B94`，磁盘、辅助内核集合和已加载模块均报告 `233243CB-BD7F-361C-8591-D74F189482E5`。首次检查时图形会话尚在自动登录，桌面就绪后复测通过。

在 `c978752` 的干净检出上，IORegistry 对 JKVgpuAccelerator 及 IOAccelerator 的查询都返回活动节点 `0x1000004b7`，其父节点 JKVgpuBridge 为 `0x1000004aa`。命令行、独立应用和四组性能对照都以连接类型 `0x4a4b0001` 打开该加速器，服务编号与父节点编号均与注册表一致。加速器将连接转交给原桥接驱动执行权限检查和分配 384 KiB 窗口。

双进程、普通内存、普通桥接窗口、新加速器窗口、独立应用 VMnet8 直连五种运行方式各完成 1,327 条命令、512 次三角形绘制，31 个资源对象全部释放。种子为 123，五份请求展开后及各项 GPU 回读核对一致。新端口的标准流与 VMnet8 直连各通过四张 256×256 画面和一张 256×192 四图层画面的桌面比对，合计 622,592 个像素。旧图形回归 309 帧也通过。

| 新端口上四组同路径对照 | 逐条耗时中位数 | 批量耗时中位数 | 中位数之比 |
|---|---:|---:|---:|
| 缓冲区填充与拷贝 | 1,768.397 ms | 166.526 ms | 10.62 |
| 纹理写入、绘制、局部更新与读回 | 625.093 ms | 224.753 ms | 2.78 |

IORegistry 同时标明该节点为 `!registered, !matched, active`。现有应用从桥接服务查找子节点并显式加载开发插件，系统的 MTLCopyAllDevices 仍返回 0，IOGPU 为空，显示仍由 VMwareFramebuffer 驱动。下文各版本的“待批准”是首次加载前的历史记录，当前驱动已运行。

```powershell
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_driver.py --user "$GuestUser" --host-key "$ExpectedHostKey" resume --driver accelerator --regress --standalone --batch-pairs 4
```

[驱动运行记录](evidence/2026-12-13/accelerator/driver.json) · [IORegistry 父子关系及快照链](evidence/2026-12-13/accelerator/attached.json) · [加速器客户端](evidence/2026-12-13/accelerator/accelerator.txt) · [独立应用](evidence/2026-12-13/accelerator/desktop.txt) · [完整回读和性能记录](evidence/2026-12-13/accelerator/metal.json) · [系统枚举及图形回归](evidence/2026-12-13/accelerator/graphics.json)

### 原版 Reims 插件与新节点的兼容性

使用上一次验收取回的 Reims.bundle，在独立进程中对同一个加速器端口运行[初始化检查](guest-metal/PortCheck.m)。两次均得到相同结果，详见[首次日志](evidence/2026-12-13/accelerator/port-first.json)和[重复验证](evidence/2026-12-13/accelerator/port-repeat.json)。

- `RgfxMetalDevice` 可以加载，调用 `initWithAcceleratorPort:` 返回 nil。对应进程的日志记录了 IOGPU 基类拒绝该节点，位置在上游 `guest/bundle/src/RgfxMetalDevice.mm` 的父类初始化分支。此时尚未执行 Reims 自己的特性和上下文协商。现有证据没有定位基类内部拒绝的具体条件。
- 独立测试上游客户端类型 `0x52474658`，IOServiceOpen 返回 `0xe00002c7`（kIOReturnUnsupported）。当前驱动仅支持项目专用类型 `0x4a4b0001`，该类型在原版插件初始化尝试之前和之后都打开、关闭成功。只调整客户端类型无法解释更早的父类初始化失败。
- 仍未发布系统插件，系统枚举结果为 0。本测试没有修改系统图形服务或安装原版插件。下一步需把系统设备的初始化条件和插件实际依赖的连接接口分开验证。

复测脚本使用已安装的加速器和本机保存的匹配插件。路径指向包含 Reims.bundle 的构建目录。[脚本](scripts/tahoe_port.py)检查插件与已验证的基准 SHA-256 一致后，才在临时目录进行测试。程序退出码为 0 表示诊断运行完毕，实际创建结果见 `result.initialized`。

```powershell
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_port.py --user "$GuestUser" --host-key "$ExpectedHostKey" --metal-build ".\artifacts\tahoe-metal-20261213-195844-848732"
```

## 纹理按需回读、绘制批处理与四图层核对

在 `51c2ef3` 的干净构建上，Metal 应用可以连续对同一张私有纹理绘制和局部上传，直到应用显式拷贝到缓冲区时才把像素传回客体。完成事件仍按每条命令回传。[客体传输](guest-metal/WindowTransport.hpp)与 [Windows 后端](src/native/guest/buffers/batch.rs)都检查纹理编号和缓冲区范围。即使两次访问的缓冲区没有相交，只要访问同一纹理就要分开提交。

新增工作使用四张 64×48 的 BGRA8 纹理，循环 32 轮。每轮对四张纹理轮换执行整张上传、清屏、两次分区着色器绘制，再分别覆盖一个移动的 11×8 区域。前 8 条命令完成后，检查客体回读区仍保留哨兵值，改写输入暂存区，然后用另外 4 条命令显式读回。[Windows 像素模型](scripts/metal_resident.py)独立复算每个通道，校验局部覆盖内容和其余图像。种子为 118，256 条只写命令及 128 次读回全部通过。回读共 1,572,864 字节，SHA-256 为 `b5c69707dc2d7a07185a23943a31fc631c40bb11e39ac39be2d0503b4d41160a`。

最后一轮把四张图像从回读缓冲区用 CPU 分别复制到四个 IOSurface，再交给四个 CALayer。IOKit 标准流对照和 VMnet8 独立应用两次都在首次采样时通过 256×192 的完整区域比对，包含全部 49,152 个像素。两个窗口的 RGB 摘要均为 `3084ac451f6272ba67700a1aed6130dd0bad0bc269f807d365e7a89b10326252`。此结果验证显示内容与图层方向，尚未证明 WindowServer 使用该 GPU 进行系统合成。

### 同一 IOKit 与 SSH 链路的纹理阶段计时

| 组别 | 先执行 | 逐条提交（毫秒） | 批量提交（毫秒） | 合入批次的纹理命令数 |
|---|---|---:|---:|---:|
| 1 | 逐条 | 665.099 | 226.571 | 371 / 384 |
| 2 | 批量 | 669.268 | 218.550 | 377 / 384 |
| 3 | 逐条 | 625.564 | 211.996 | 379 / 384 |
| 4 | 批量 | 640.269 | 201.377 | 381 / 384 |

两种模式都执行同样的 256 次写入和 128 次按需回读。计时覆盖 32 轮编码、核对、传输与完成等待，结束于四图层显示之前。耗时中位数从 652.684 毫秒降至 215.273 毫秒，约为原来的 33%，中位数之比为 3.03。这个对照衡量了命令合并的影响，未单独测量延迟回读的收益。独立应用直连的一次样本为 144.952 毫秒，未计入四组对照。

完整回归在双进程、内存窗口、IOKit 窗口和独立应用中各完成 1,327 条命令，含 512 次三角形绘制。每条路径创建并释放 31 个对象。另有 309 帧旧图形回归通过。着色器仍限定为样例库中的两个入口，每个设备一条队列，私有纹理宽高上限 128，跨机显示尚有 CPU 拷贝。实机使用已批准的 JKVgpuBridge，测试时新扩展尚未获批。

复测时按照下文的独立应用流程启用 `--standalone --batch-pairs 4`。报告中的 `pairs.image_summary` 对应纹理阶段，`pairs.summary` 对应独立的缓冲区阶段。

[完整报告](evidence/2026-12-13/resident/metal.json) · [四组计时原始日志](evidence/2026-12-13/resident/pairs/) · [独立应用日志](evidence/2026-12-13/resident/desktop.txt) · [Windows 后端](evidence/2026-12-13/resident/desktop-host.txt) · [IOKit 对照](evidence/2026-12-13/resident/iokit.txt) · [构建清单](evidence/2026-12-13/resident/windows.json) · [桥接驱动](evidence/2026-12-13/resident/driver.json) · [系统图形回归](evidence/2026-12-13/resident/graphics.json) · [加速器状态](evidence/2026-12-13/resident/accelerator-observed.json)

## 早期缓冲区异步提交和批次验证

`8eee4f6` 在同一台 Tahoe、同一 IOKit 连接方式和同一 SSH 传输路径上，交替运行了四组逐条与批量提交。每次执行完整的 943 条命令，仅对最后 384 条缓冲区填充与拷贝单独计时。四组逐条提交的耗时中位数为 **1,766.216 毫秒**，合并后为 **174.828 毫秒**，耗时下降约 90.1%。计时范围包含该段的客体编码、传输、GPU 执行、结果回传、回调及内存核对，不含应用启动、截图等待和前 559 条命令。

| 组别 | 先执行 | 逐条耗时（毫秒） | 批量耗时（毫秒） | 合并的命令 / 批次 | 减少的协议请求 |
|---|---|---:|---:|---:|---:|
| 1 | 逐条 | 1,755.940 | 178.392 | 377 / 52 | 890 |
| 2 | 批量 | 1,756.988 | 214.061 | 368 / 54 | 864 |
| 3 | 逐条 | 1,775.444 | 171.263 | 375 / 51 | 887 |
| 4 | 批量 | 1,788.051 | 139.314 | 379 / 48 | 899 |

这段工作上传 482,168 字节、回读 961,260 字节。四组测试的 GPU 起止时间差累计介于 2.553 和 2.610 毫秒。耗时变化主要体现请求往返和队列等待的开销，无法从这里推算像素着色、桌面合成或游戏帧率。独立 .app 走 VMnet8 的单次样本为 76.144 毫秒，376 条命令组成 51 批，其余 8 条单独提交。它没有参与上表的同链路统计。

### 工作负载与核对方式

- [客体应用](guest-metal/Queue.mm)每轮依次 enqueue 8 条命令，随后按逆序 commit。前 7 次 commit 后检查队首仍能阻止后续回调，最后提交队首，全部 8 条完成后才复用区间。48 轮逐条检查调度、完成、回读内容及未写入区间。
- [窗口传输](guest-metal/WindowTransport.hpp)只合并已经到达提交环的独立操作。每批上限 8 条、64 KiB。检查源和目标区间，遇到相交、环尾填充、纹理、绘制或其他不支持的命令时截断批次。单条路径仍可独立工作。
- [Windows 后端](src/native/guest/buffers/batch.rs)验证每条上传、命令及读回的对应关系，校验整批后才一次发布环位置、写一次门铃。按序号和对象编号收集完成事件，整批完成后按原提交顺序返回。每批使用的门铃数量可从宿主日志的 RGFX07_BATCH 查看，客体队列门铃和宿主门铃单独统计。
- [独立验证脚本](scripts/metal_batch.py)记录原始发送字节数和摘要，再去掉每批增加的 8 字节外层头。对照、批量及独立应用的请求展开后均为 1,680,479 字节，SHA-256 为 `e13a2a32ef98177c459ffd5d6b94dc0d6c8b78295c85a1470ab7c46a89fbe545`。回传共 24,582,788 字节。种子为 64，异步部分回读 SHA-256 为 `9a92f1a56ff1ba7951460211a111a23d9a2d01f8943990b6af0d1b3838daaa1a`。

本轮双进程、普通内存、IOKit 和 VMnet8 桌面应用均通过 943 条命令，调度和完成回调各 943 次，27 个对象均已释放。两条显示路径各有 4 帧完整屏幕区域相符，独立图形回归 309 帧通过。系统加速器扩展仍未批准，实机连接使用原桥接驱动。当前只有填充和拷贝进入批次，纹理和着色器操作仍按单条处理。

复测时使用下方独立应用流程，在 `--standalone` 后追加 `--batch-pairs 4`。如只需同链路对照，可独立执行下列命令，不要求窗口可见。

```powershell
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_metal.py --user "$GuestUser" --host-key "$ExpectedHostKey" --iokit --batch-pairs 4
```

[完整试验报告](evidence/2026-12-13/batches/metal.json) · [四组原始日志](evidence/2026-12-13/batches/pairs/) · [独立应用日志](evidence/2026-12-13/batches/desktop.txt) · [宿主日志](evidence/2026-12-13/batches/desktop-host.txt) · [IOKit 日志](evidence/2026-12-13/batches/iokit.txt) · [Windows 构建清单](evidence/2026-12-13/batches/windows.json) · [桥接驱动](evidence/2026-12-13/batches/driver.json) · [系统图形回归](evidence/2026-12-13/batches/graphics.json) · [加速器状态](evidence/2026-12-13/batches/accelerator-observed.json)

## 多缓冲区和多纹理

在 `3191c9c` 的干净构建上，使用已加载的 JKVgpuBridge 1.0.0 和原 384 KiB 映射完成验证。[客体资源表](guest-metal/WindowResources.hpp)按 256 字节对齐，从映射后 256 KiB 中寻找能放下请求的第一块空闲区间。分配按实际长度记账，复用时清零。控制消息确认后更新对象编号与区间的对应关系。传输线程按命令中的编号取位置，缓冲区可以轮流作输入和输出。[共享校验代码](guest-wire/metal.rs)同时供 Windows 后端与客体双进程服务使用。

| 项目 | 已实测的行为 |
|---|---|
| 共享缓冲区 | 同时存在 8 个，含 257 字节和 64 KiB 等不同长度。支持 `newBufferWithBytes:length:options:`，修改初始化数据后对象仍保留原值 |
| 区间复用 | 对 8,192 字节缓冲区做 GPU 填充，释放后在同一位置分配 6,144 字节，逐字节验证清零。两次局部拷贝后检查相邻对象和未写区域 |
| 容量和边界 | 拒绝零长度、第 9 个对象和区域已满时的新分配。检查环区越界、地址回绕、已释放编号、上传与回读区间重叠 |
| BGRA8 私有纹理 | 同时保留 64×32、128×32、64×64、128×64 四张纹理。反序读回后以 64×16 替换其中一张，再次核对其余三张。源偏移 256 字节，目标偏移 512 字节，逐字节检查目标区前后的哨兵 |
| 生命周期 | 累计 11 个缓冲区、6 张纹理、8 个栅栏、1 个库、1 条图形管线。共 27 个对象，全部释放 |

最初的复用检查没有收到旧对象的销毁确认。将 `contents` 的内部指针访问放入填充阶段的自动释放池并排空后，原地址复用和清零均通过。测试保留了该生命周期条件。

正式验收使用种子 74。双进程、普通内存窗口、IOKit 窗口、VMnet8 直连独立应用均完成 559 条命令，提交字节流和去时间戳的事件一致。新增 15 条命令的 225,280 字节由 Windows 独立重建，四份回读的 SHA-256 均为 `f5092c1fe950184addd28bca7292a3332f04240ff522a6b76a6ccba9fe52087a`。IOKit 与直连应用各有四帧通过实际桌面整窗核对。另一路旧图形回归的 309 帧仍一致。

当前实现每个设备只有一条队列，单缓冲区至多 64 KiB，GPU 拷贝要求四字节对齐。多纹理测试覆盖私有 BGRA8 上传和读回，宽高上限均为 128。着色器绘制仍限定 128×128 目标及指定的顶点和片元入口。IOKit 和直连应用均使用原桥接驱动。重启后再次查询，新扩展已在磁盘上，未进入 AuxKC 或当前内核，仍待系统批准。尚未验证加速器专用连接，也未实现系统 Metal 设备枚举和 WindowServer 自身加速。

[多资源验收报告](evidence/2026-12-13/resources/metal.json) · [独立应用](evidence/2026-12-13/resources/desktop.txt) · [Windows 后端](evidence/2026-12-13/resources/desktop-host.txt) · [IOKit 对照](evidence/2026-12-13/resources/iokit.txt) · [构建清单](evidence/2026-12-13/resources/windows.json) · [原桥接驱动](evidence/2026-12-13/resources/driver.json) · [Aqua 与图形回归](evidence/2026-12-13/resources/graphics.json) · [重启后加速器状态](evidence/2026-12-13/resources/accelerator-observed.json)

## 桌面应用通过 VMnet8 直连

在 `b8481d1` 的干净构建上，Tahoe 的 Launch Services 通过 `open` 启动独立 .app，程序将标准输入和输出指向 /dev/null，从应用的 PlugIns 目录加载 JKWindow.bundle。插件返回可在调用者侧持有的 Metal 设备对象，设备负责映射驱动窗口、管理工作线程和传输连接。应用完成资源回收后显式结束会话。连续两次结束会话时，第一次返回实际提交数，第二次返回 0。

首次由客体连接宿主临时端口的测试未收到任何回复，原因未确定。已验证的方向为 Windows 主动连接 Tahoe。客体在 VMnet8 租约对应的私有地址上临时监听，仅接收指定宿主地址的一次连接，随后关闭监听端口。Windows 核对所选本机地址、对端地址和 RGFX07 握手。命令和回读经 TCP 传送，SSH 只在这条独立应用路径上负责准备、启动、采集诊断和清理。旧的标准流路径保留作为对照。该直连仅适用于受控测试网络，未增加加密或对端身份认证。测试未更改 Windows 防火墙。

| 正式验收，种子 64 | IOKit + SSH | IOKit + 独立应用直连 |
|---|---:|---:|
| 发送 / 回传字节 | 1,040,139 / 23,376,869 | 1,040,139 / 23,376,869 |
| 命令完成 / 三角形绘制 | 544 / 256 | 544 / 256 |
| 纹理及 IOSurface 逐帧核对 | 160 帧 | 160 帧 |
| VIX 屏幕核对 | 4 帧全部相符 | 4 帧全部相符 |
| 包含窗口驻留、取样及启动的单次耗时 | 10.044 秒 | 9.171 秒 |

发送字节流、设备能力、管线信息、去时间戳事件和 GPU 回读的摘要分别跨路径一致。第 96、117、138、159 帧各 256×256，独立应用四次均首次取样通过，两个进程的屏幕区域 RGB 摘要也逐帧一致。另有 309 帧独立回归通过。两种启动方式的计时范围不同，单次用时不能用于推断链路带宽或帧率。

早期种子 87 测试在屏幕中央复现了四帧同样的差异，每帧 10,992 个像素集中在顶部 44 行。GPU 回读一致，具体遮挡来源未确定。测试窗口已改在可见桌面左侧，仍逐像素检查完整窗口。直连验收在报告屏幕差异前先保存独立的传输验证结果。宿主还报告了 `metal2vulkan-degrade-device-color-conversion` 精度提示，当前样例像素相符，其他格式与着色器未作等价性保证。

### 复测独立应用

先按下方流程构建 Windows 和 SSH 客体程序，准备好 Pillow、已批准的桥接驱动和已解锁的桌面。

```powershell
$python = ".\artifacts\ssh-env\Scripts\python.exe"
& $python -X utf8 -u scripts/tahoe_driver.py --user "$GuestUser" --host-key "$ExpectedHostKey" resume --driver bridge --regress --standalone
```

测试脚本在完成时清理临时 .app，不在系统中安装图形插件。独立应用还需测试脚本交换临时端点，后端每次接收一个应用会话。当前设备由程序主动加载。加速器驱动获批且加载后，用 `--driver accelerator` 要求独立应用和标准流对照都从加速器端口进入。此次实测新扩展仍待系统批准，只有普通桥接路径计入验收。

[桌面应用验收](evidence/2026-12-13/standalone/metal.json) · [应用日志](evidence/2026-12-13/standalone/desktop.txt) · [Windows 后端日志](evidence/2026-12-13/standalone/desktop-host.txt) · [IOKit 对照](evidence/2026-12-13/standalone/iokit.txt) · [Windows 构建](evidence/2026-12-13/standalone/windows.json) · [桥接驱动](evidence/2026-12-13/standalone/driver.json) · [系统图形回归](evidence/2026-12-13/standalone/graphics.json) · [加速器状态](evidence/2026-12-13/standalone/accelerator-status.json)

## 独立设备插件与加速器连接

在 `589b339` 的干净构建上，[测试程序](guest-metal/Queue.mm)单独链接系统框架，开发会话显式加载 [JKWindow.bundle](guest-metal/Device.mm)。程序只从同一个 `id<MTLDevice>` 创建队列、两个缓冲区、私有纹理、着色器库和渲染管线。应用检查队列、缓冲区、命令缓冲、纹理、库、着色器、管线和编码器所属设备。构建脚本用 `nm` 核对应用没有 Reims 或 IOServiceOpen 符号，并检查实现位于插件中。上游未修改的 Reims.bundle 在单独的进程中测试加载，未安装至系统。

[Windows 设备服务](src/native/guest/buffers.rs)支持在创建首个资源前查询一次能力页。它从当前 Reims 实例读取协议版本、特性位和 11,672 字节的 RgfxDeviceInfo。客体用上游 RgfxCaps 解析，Windows 再从回传数据独立解码并比较。双进程、内存窗口和 IOKit 窗口均读到 NVIDIA GeForce RTX 4060 Laptop GPU，线程组各维上限为 1024、1024、64。能力包连同 16 字节头的 SHA-256 为 `c3c356d4fce44889a8f6fda8a566f111f47df99fd5c9e6005ec9628f91f1a329`。

设备名和标识来自远端后端。`589b339` 只支持单队列、两个固定 64 KiB 槽、一张 128×128 纹理及指定绘制管线，后续版本扩展了缓冲区和纹理能力。主机支持的型号和特性不能用作客体通过系统 Metal 兼容性测试的证据。普通进程通过系统 Metal 枚举仍得到 0 个设备。

本轮使用种子 87，三条路径分别完成 544 条命令、256 次三角形绘制和 160 帧纹理读回，逐条完成事件及图像数据一致。IOKit 路径的四帧全窗口 RGB 比对均首次通过，另有 309 帧图像回归通过。测试期间有两次早期屏幕检查失败，第 96 帧相差 181,336 个通道值。第二次取样前已确认 CGSSessionScreenIsLocked 为真。通过 vmrun 正常关机并启动、自动登录后重测通过。脚本现在分别在开始、显示前和显示后检查桌面会话状态。

### 加速器驱动及验收

[JKVgpuAccelerator](guest-macos/kernel/JKVgpuAccelerator/Accelerator.cpp) 使用 SDK 的 IOAccelerator 基类，父节点指定既有的 JKVgpuBridge，保留原显示服务。它只转交专用连接类型，并由桥接驱动对原调用者执行权限检查及窗口管理。当前版本设计为加载后附加到父节点，不调用 registerService，也不发布系统 Metal 插件键。上游 `guest/kext/src/RgfxAccelerator.cpp` 的启动记录指出，在配套系统插件就绪之前发布加速器曾导致 WindowServer 反复退出。系统发布和 WindowServer 合成需要后续单独实现、验收。

当前测试客户端从桥接服务的子节点查找加速器。`initWithAcceleratorPort:` 检查 IOAccelerator 继承关系、父节点、注册表编号和窗口 ABI，然后用专用类型打开连接。安装前实测加速器缺失时返回 3，向 Windows 发送 0 字节。若要求加速器路径，脚本不会用普通桥接窗口替代。

两次独立构建的 UUID 均为 `233243CB-BD7F-361C-8591-D74F189482E5`，二进制及 Info.plist 的哈希相同。kmutil 将四个 IOAccelerator 依赖解析到 IOGraphicsFamily 600。新扩展已安装到测试机的 /Library/Extensions，首次加载返回 27，安装记录显示等待系统批准，尚未写入 AuxKC。原桥接驱动仍在运行。后续应以实时状态为准，沿用下方账户和主机公钥参数。

```powershell
$python = ".\artifacts\ssh-env\Scripts\python.exe"
$accel = @("-X", "utf8", "-u", "scripts/tahoe_driver.py", "--user", "$GuestUser", "--host-key", "$ExpectedHostKey", "--driver", "accelerator")
& $python @accel status
& $python @accel resume --regress --present
```

验收要求新扩展的磁盘、AuxKC 和已加载 UUID 相符，启动日志出现附加标记，实际加速器连接回报不同的父子服务编号，第四条路径的命令、事件及 GPU 图像摘要与其他三条一致，并在第四条路径上核对四帧屏幕输出。

[三路径设备报告](evidence/2026-12-13/device/metal.json) · [IOKit 日志](evidence/2026-12-13/device/iokit.txt) · [Windows 检查](evidence/2026-12-13/device/windows.json) · [桥接驱动](evidence/2026-12-13/device/driver.json) · [Aqua 和系统设备枚举](evidence/2026-12-13/device/graphics.json) · [扩展首次安装](evidence/2026-12-13/device/accelerator-install.json) · [内核依赖解析](evidence/2026-12-13/device/accelerator-imports.txt)

## 早期图形管线、绘制和桌面显示

在 `17cdf4c` 的干净构建上，客体[队列客户端](guest-metal/Queue.mm)使用上游 `RgfxLibrary` 加载 7,094 字节的 `depth_denormals.metallib`。它通过 `newFunctionWithName:` 取得 `cover` 和 `paint`，以 `MTLRenderPipelineDescriptor` 建立 BGRA8 渲染管线。[宿主](src/native/guest/buffers.rs)收到创建请求后送给 Reims，将实际的 80 字节管线反射结果返回客体。客体按本地控制请求序号交给 `RgfxReplyReader`。这条管线的创建状态成功，宿主返回的 `gpu_resource_id` 和 `max_total_threads_per_threadgroup` 均为 0。绘制绑定使用有效的 Reims 对象编号。当前[协议校验](guest-wire/metal.rs)仅接受这份着色器库、指定的两段着色器和已验证的绑定布局。

本轮种子为 16。双进程、普通内存和驱动映射三条路径各运行一次完整测试，三个方向的核对分别覆盖客体发出的字节流、去掉时间戳的完成事件及管线反射、GPU 回读。各项摘要均跨路径一致。

| 每条路径的检查 | 实机结果 |
|---|---|
| 命令缓冲 | 192 轮填充和拷贝共 384 条，加上 96 帧纹理测试和 64 帧绘制，共 544 条。调度、完成回调各 544 次 |
| 着色器绘制 | 每帧绑定 1 份顶点参数和 4 份片元颜色，移动裁剪分界，绘制 4 次三角形。共 256 次绘制，上传 66,560 字节常量 |
| 纹理和 IOSurface | 160 帧逐像素比较，共 10,485,760 字节。回读及 IOSurface 行摘要均为 `4410d9dc9f2a58d5a2ca6c41442c6355bcb3416203f79324d74a7d265bcd69ac` |
| 对象生命周期 | 2 个缓冲区、8 个栅栏、1 张纹理、1 个库和 1 条管线均已释放 |
| 其他回归 | 独立 IOKit 96 条命令、3 MiB 比对通过。另一路图像回传 309 帧与宿主 GPU 输出相符 |

在 IOKit 路径中，客体从 GPU 回读区用 CPU 复制到 IOSurface，把同一张表面交给 AppKit 窗口内的 CALayer。Windows [通过 VIX 读取屏幕](scripts/vm_screen.py)，以种子、帧号和缩放比例独立重建 RGB。四次均首次读取即完全匹配。屏幕分辨率为 2063×1334，测试区域左上角为 (903, 539)，累计检查 262,144 个像素。帧号从 0 开始。整屏与裁剪图均未落盘，报告只记录位置、像素数、采样次数和测试区域 SHA-256。显示时会驻留一段时间供采样，运行耗时不代表帧率。

| 帧号 | 实际屏幕测试区域 RGB 的 SHA-256 |
|---:|---|
| 96 | `5235f0283297df105f7bcd16beacd6c1af169e07f99a8129e45ea89e09a82d54` |
| 117 | `d84df8011a0f8a8feec078556650d31a1e69509da65ca299a075cda8b7967573` |
| 138 | `a334d1fc4678df63af55de5f52104ae617df52665bf7a37882d5ae869876255d` |
| 159 | `47595ea07fa2eb54ee0cb9f210cc07c7a851e7eeecea0ceead21aa1acc4ec217` |

### 复测

沿用下方驱动验收流程的 `$GuestUser` 和已核对的 `$ExpectedHostKey`。运行中的测试机需要一个已登录、未锁屏的图形会话和已加载的 JKVgpuBridge。仅 `--present` 需要 Pillow 及宿主 Workstation 的 VIX 库。该选项在屏幕中央短暂显示测试窗口。登录口令通过终端读取。

```powershell
& .\scripts\build-guest.ps1 -Ssh
& .\scripts\verify.ps1 -CheckRunningTahoe -CheckDisplay
$python = ".\artifacts\ssh-env\Scripts\python.exe"
& $python -m pip install --only-binary=:all: "Pillow==13.0.0"
& $python -X utf8 -u scripts/tahoe_driver.py --user "$GuestUser" --host-key "$ExpectedHostKey" resume --driver bridge --regress --present
```

[桌面核对与三条路径报告](evidence/2026-12-13/pipeline/metal.json) · [IOKit 原始输出](evidence/2026-12-13/pipeline/iokit.txt) · [驱动状态](evidence/2026-12-13/pipeline/driver.json) · [图形设备与回归](evidence/2026-12-13/pipeline/graphics.json) · [Windows 构建及摘要](evidence/2026-12-13/pipeline/windows.json)

### 系统设备接入

在 `17cdf4c` 上，应用直接创建 Reims 对象，传入的设备为 `nil`。驱动映射窗口是客体内的 384 KiB 区域，跨机数据仍走 SSH。Aqua 会话和插件加载前后均枚举到 0 个 Metal 设备，IORegistry 中仅有 VMwareFramebuffer，未出现 IOAccelerator 或 IOGPU。此次显示证明窗口能够呈现图像，合成器使用的渲染设备还未改变。

另外在同一台测试机用 macOS 26.5 SDK 对上游 `d06718d` 的 [11 个目标文件](evidence/2026-12-13/pipeline/accelerator-objects.json)做了试编译。在上游 `guest/kext` 目录执行 `make -j 4 -k ARCH_NAME=x86_64` 并逐项传入记录中的 `targets`，核对每个产物是 x86_64 的 Mach-O 目标文件及其跨机 SHA-256。仅编译到 .o，未做 KDK 布局和导入检查、最终链接、安装或加载。

接入的下一处差异是上游 `guest/kext/src/RgfxAccelerator.cpp` 中的 `RgfxAccelerator::start`。它依赖 IOPCIDevice、BAR0 寄存器、设备标识与协议版本、BAR2 区域。当前测试机显示设备为 `15ad:0405`，上游所需的 `1234:5247` 不存在。下一步需把加速器对设备的依赖与命令队列分开验证，保留原 VMware 显示链路，独立检查系统能否发现和打开加速器。

## 早期纹理及 IOSurface 实机核对

在 `72894ea` 的干净构建上，原来的已批准驱动直接通过验收，没有再次申请加载。每条路径用相同的种子 58，先跑 192 轮缓冲区填充与局部拷贝，再创建一张 128×128 的 BGRA8 私有纹理并连续执行 96 帧。驱动、普通内存和双进程三条路径分别收到 480 次调度和 480 次完成，使用的两个缓冲区、八个栅栏、一张纹理均已释放。

| 纹理操作 | 帧数 | 检查内容 |
|---|---:|---|
| 整帧上传 | 3 | 完整覆盖纹理，检查所有通道 |
| 局部上传 | 70 | 右下角单像素、整行、整列和不规则矩形，行距按 256 字节对齐，行尾填入非零字节 |
| 不上传直接读回 | 15 | 改写客体暂存区后，GPU 纹理仍保留上一帧 |
| MTLRenderCommandEncoder 清屏 | 8 | 使用清除和保存动作写入颜色附件，随后局部更新必须保留未变区域 |

每条路径的纹理上传量为 528,896 字节，回读量为 6,291,456 字节。Windows 按种子和帧号独立计算期望像素。客体在完成回调里比对 GPU 回读，再由 CPU 逐行复制到同一张 IOSurface 并在只读锁下重新计算 SHA-256。三个 IOSurface 摘要均与对应的 GPU 纹理回读一致。该版本只验证了清屏，后续绘制和显示见上方记录。

使用下方 `resume --driver bridge --regress` 流程复测。独立的 309 帧图像回传测试也通过，未把它计入上述 96 帧。

[IOKit 客户端日志](evidence/2026-12-13/texture/iokit.txt) · [三条路径的完整记录](evidence/2026-12-13/texture/metal.json) · [驱动状态](evidence/2026-12-13/texture/driver.json) · [Aqua 和图像回归](evidence/2026-12-13/texture/graphics.json) · [Windows 构建](evidence/2026-12-13/texture/windows.json)

## 桥接驱动实机验收

在 `aab0bcd` 的干净检出上，已批准的同一份 JKVgpuBridge 1.0.0 在两次不同的冷启动中自动注册到 IORegistry。磁盘、AuxKC 和已加载的模块 UUID 均为 `30935E6C-1B61-324B-ACD0-93D9FE4E4BD1`。这两次恢复没有重装驱动、再次发出加载请求或要求用户重新批准。

| 项目 | OC4VM 3.0.1 Intel 详细模式 | 原引导盘及原 NVRAM |
|---|---:|---:|
| 从 EFI 引导至 Tools 心跳恢复 | 62.084 秒 | 61.050 秒 |
| 独立 IOKit 映射检查 | 96 条命令，3 MiB 全部相符 | 96 条命令，3 MiB 全部相符 |
| 真实窗口的 Metal 调度和完成回调 | 各 384 次 | 各 384 次 |
| 窗口中提交环 / 完成环累计字节 | 50,592 / 18,448 | 50,592 / 18,448 |
| 三种队列路径的提交、回读、去时间戳事件摘要 | 每项各自一致 | 每项各自一致 |
| 另行运行的图像回读 | 309 帧相符 | 309 帧相符 |

每个启动会话内复用同一随机种子比较三条路径，跨会话种子不同。驱动分配的窗口在 macOS 客体内使用，跨机传输仍走 SSH。原生队列直接创建上游的对象，系统没有原生图形加速器实例。IOKit 映射的成功仅证明数据链路可用。

17:00 正常重启时，客体曾停在苹果标志约 45% 处。获得测试机操作授权后，保存日志、强制关机并创建故障现场冷快照。详细启动盘使用已验证的 OC4VM 官方镜像和独立的 NVRAM 副本，原引导盘的快照链未改写。首次验收后正常关机，接回原盘与原 NVRAM 并创建第四个冷快照，随后通过第二次验收。两次冷启动都有一条 restricted lookup table 错误，后续均出现 ready 及实际加载记录。没有找到能解释前一次停滞的 panic 报告，不能断定是驱动或引导介质造成。

[启动和服务记录](evidence/2026-12-13/bridge-live/summary.json) · [详细模式驱动](evidence/2026-12-13/bridge-live/verbose-driver.json) · [详细模式 Metal](evidence/2026-12-13/bridge-live/verbose-metal.json) · [原配置驱动](evidence/2026-12-13/bridge-live/normal-driver.json) · [原配置 Metal](evidence/2026-12-13/bridge-live/normal-metal.json) · [原配置图像回传](evidence/2026-12-13/bridge-live/normal-graphics.json) · [宿主回归](evidence/2026-12-13/bridge-live/windows.json)

## 驱动安装与重启后验收

[驱动脚本](scripts/tahoe_driver.py)仅操作指定的 Tahoe 测试机。项目中有两个独立的扩展，`JKLoadProbe` 用于核对原生审批和加载，`JKVgpuBridge` 用于实际测试 IOKit 连接和数据映射。系统批准由本机管理员在 macOS 界面完成。脚本不操作安全提示，不编辑 OpenCore，不自动重启。主机指纹取自预先核实的记录，测试机本地密码由终端无回显读取，仅在本次运行中用于 SSH 和 sudo。

在已有宿主程序和 SSH 环境的检出中，以下命令分别构建、部署及恢复桥接驱动。它们是独立入口。已提交过的版本在人工批准并重启后直接用 resume。只有发生新部署时才需要 deploy。

```powershell
$python = ".\artifacts\ssh-env\Scripts\python.exe"
$driver = @("-X", "utf8", "-u", "scripts/tahoe_driver.py", "--user", "$GuestUser", "--host-key", "$ExpectedHostKey", "--driver", "bridge")
& $python @driver build
& $python @driver deploy
& $python @driver resume --regress --wait 600
```

- `build` 在客体临时目录构建，下载并校验产物，桥接驱动还运行普通内存对照。
- `status` 核对已安装文件、AuxKC 和已加载列表，不发出加载请求。
- `deploy` 校验项目清单，按需安装，向系统申请一次加载。已在运行的同一构建仅做核验。不会自动卸载旧驱动或覆盖不同版本的桥接驱动。
- `resume` 不重新安装。启动会话改变且目标已进入 AuxKC 后，如果驱动尚未运行，才会恢复之前被阻止的加载。遇到审批时退出等待或按 `--wait` 指定秒数重新连接。退出等待后可以再次运行，任务记录在 `artifacts/tahoe-driver`。不保存密码。
- `--regress` 在运行身份核对通过后执行原生 Metal 和图形回读验收。测试结束后再次核对启动会话、磁盘链和驱动身份。脚本退出码 0 表示所选动作通过，2 表示尚未到达运行状态，需看 progress.json 中的具体原因。

[驱动状态判断](scripts/driver_state.py)使用 UUID 判定，文件名或版本号相同不足以通过。观测记录中 disk 为安装文件，aux 为辅助内核集合，loaded 为运行中的内核模块。连接中断后保留已提交记录，等待同一会话期间不会自动重复请求。每次新的启动都重新核验测试机身份和目标文件。开机后 SSH 地址由 VMware 的当前租约解析。

### 已验证的范围

- [已批准的探针 1.0.1 自动恢复](evidence/2026-12-13/driver/probe-resume.json)及[同一构建再次部署](evidence/2026-12-13/driver/probe-same.json)均已通过。第二次没有执行安装或发出加载请求。自动回归包括[原生 Metal 命令和回调](evidence/2026-12-13/driver/probe-resume-metal.json)以及[跨机图像和 Aqua 会话](evidence/2026-12-13/driver/probe-resume-graphics.json)。这些图形测试沿用现有用户态链路。
- [JKVgpuBridge](guest-macos/kernel/JKVgpuBridge/Bridge.cpp)作为独立 IOService 在 IOResources 上匹配，提供 IOUserClient 和每次连接独立清零的 384 KiB 窗口。只允许一个连接占用服务，不替换 VMware 的显示驱动。窗口划分为提交区、完成区、上传区和读回区。内核不解析 GPU 命令，客户端通过已有 RGFX05 接口发送，Windows 后端实际执行。
- [客户端](guest-macos/kernel/JKVgpuBridge/WindowCheck.cpp)将普通内存对照和真实 IOKit 映射分开。真实测试必须成功打开服务、映射指定长度的内存、验证初始数据、执行 [96 条 GPU 操作](guest-macos/kernel/JKVgpuBridge/WindowGPU.cpp)、核对 3 MiB 回读并解除映射。缺少服务或映射失败会直接报错，不切换到对照模式。
- [桥接组件构建和对照结果](evidence/2026-12-13/driver/bridge-build.json)、[首次部署](evidence/2026-12-13/driver/bridge-deploy.json)和[等待阶段记录](evidence/2026-12-13/driver/bridge-wait.json)分别记录了构建检查、系统批准请求和再次连接的状态。[Windows 回归](evidence/2026-12-13/driver/windows.json)已通过。普通内存对照成功不能证明真实映射通过，桥接服务也不等同于系统 Metal 设备。

用户批准桥接驱动后，[重启前后的记录](evidence/2026-12-13/driver/bridge-restart.json)显示磁盘和 AuxKC 的 UUID 同为 `30935E6C-1B61-324B-ACD0-93D9FE4E4BD1`，原启动会话中尚未运行。旧脚本把这种情况标为 awaiting_approval，修正后的分类是 awaiting_restart。在 17:00 的正常重启中，VMware 日志记录了进入 OpenCore 和固件交接，随后 Tools 心跳超时。到该记录的采集时点为止，SSH 仍未恢复。记录中 loaded_after_reboot 为空表示无法观测，不能判断驱动是否运行或是否引发启动异常。恢复程序对连接超时单独记录 guest_unreachable，不会因此再次发起加载或重启。

## 驱动批准前的原生 Metal 窗口对照

在 `92c9e92` 上，应用和后台工作线程可以在同一个 384 KiB 窗口中交换命令。客户端直接把上游 RgfxRingWriter、RgfxReplyReader 和两个 MTLBuffer 的内容放进窗口。后台线程从提交环读取命令，将命令和源数据传给 Windows，在目标数据写回后再发布完成记录。完成线程只在完成环已请求通知时接收唤醒。窗口索引沿用 [Window.h](guest-macos/kernel/JKVgpuBridge/Window.h)，跨机的对象编号和逻辑偏移沿用 RGFX07。

| 路径 | 窗口来源 | 验收情况 |
|---|---|---|
| 双进程基准 | 进程共享的文件映射 | 384 次调度、384 次完成，全部通过 |
| 单进程普通内存对照 | 384 KiB 进程内存 | 384 次调度、384 次完成，全部通过 |
| 单进程 IOKit | JKVgpuBridge 的 IOConnectMapMemory64 映射 | 检查时服务未注册，程序返回 3，未发出 GPU 数据 |

每条可运行的路径都用了同一随机种子，校验 192 轮填充及局部拷贝。两条已通过的路径，提交的 337,199 字节、回读的 12,852,864 字节和去掉 GPU 时间戳的完成事件分别具有相同的 SHA-256。[回传校验程序](scripts/metal_readback.py)独立检查事件顺序、对象、时间、每一段像素数据和清理回执。一次整套回归中双进程耗时 4.282 秒，普通内存对照耗时 9.793 秒，单次结果不适合作为性能结论。

使用 `tahoe_driver.py resume --driver bridge --regress` 并补齐账户和主机指纹参数，桥接驱动验收通过后，Metal 测试还会要求第三条路径通过同样的比对。单独运行 `tahoe_metal.py` 默认只测试前两条路径，加 `--iokit` 可强制要求第三条。两种单进程模式共用 [WindowTransport.hpp](guest-metal/WindowTransport.hpp)，真实映射不会回退到普通内存，只有解除映射并关闭连接成功才写出通过标记。更新用户态客户端后复核了 kext 和 Info.plist，二者均与已提交审批的构建相同。

[Metal 对照及驱动预检](evidence/2026-12-13/metal-window/metal.json) · [图形回读和 Aqua 结果](evidence/2026-12-13/metal-window/graphics.json) · [驱动任务记录](evidence/2026-12-13/metal-window/probe.json) · [宿主端回归](evidence/2026-12-13/metal-window/windows.json)

## 原生 Metal 对象与设备服务

`0c0e78f` 使用客体自己的 Apple Clang 和系统框架，分别构建两个 macOS 程序和一个插件。两个程序运行在不同进程中。

- [独立插件检查](guest-metal/BundleCheck.m)从临时目录用 NSBundle 加载完整的上游插件，验证主类来自该插件并遵循 MTLDevice 协议。主类是 RgfxMetalDevice，父类是 IOGPUMetalDevice。实机没有 RgfxAccelerator 服务，加载前后 MTLCopyAllDevices 均为 0，系统默认设备为空。此检查没有往系统目录安装插件。构建脚本在上游源码中统计到 267 处标记为 RGFX_UNSUPPORTED 的成员。
- [原生队列客户端](guest-metal/Queue.mm)直接构造上游 RgfxCommandQueue 和 RgfxBuffer，对象的 device 参数为 nil。随后用 Metal 协议的 commandBuffer、blitCommandEncoder、fillBuffer、copyFromBuffer、commit 和回调接口运行任务。此路径独立于系统设备枚举，未让完整插件创建设备。应用代码没有自行拼装命令缓冲区。

队列客户端将上游的 RgfxRingWriter 和 RgfxReplyReader 放在客体进程共享的映射上，设备进程接收上游序列化器产生的 QUEUE_CREATE，按其布局创建 Reims 队列。共享区映射和对象 ID 由[设备进程](guest-macos/src/metal/service.rs)及[两端的命令校验](guest-wire/metal.rs)检查。RGFX07 通过 SSH 将 8 个队列栅栏和 2 个缓冲对象的生命周期及命令流交给 Windows。Windows 为每个缓冲区分配独立的本地存储，保留客体对象编号。复制前上传源范围，GPU 完成后回传目标范围。设备服务先写回共享区，再发布完成事件。

客体 RgfxCompletionThread 通过管道接收 Reims 设备模型的中断通知，一次唤醒能取走多条记录。每轮先后提交两个命令缓冲区。第二条的完成回调先核验目标缓冲区再发出信号，应用收到信号后才调用 waitUntilCompleted。因此这项测试能区分后台完成和等待线程自行处理完成环。设备服务当前仍逐条等待 Windows 回读，两条在途的客体命令不代表 GPU 并行执行。

| 干净构建上的实机核对 | 结果 |
|---|---|
| 填充及局部拷贝 | 192 轮，384 条命令，各有 384 次调度和完成回调 |
| 回调内的内容检查 | 192 × 65,536 字节全部一致 |
| 资源回收 | 10 个对象全部释放，关闭上下文后无剩余队列 |
| 数据量 | 上传 269,952 字节，GPU 回读 12,852,864 字节 |
| 事件 | 门铃 383 次，设备模型中断 192 次，完成线程收到 192 次 |
| GPU 时间 | Windows 和 macOS 报告的累计值均为 4,407,936 ns，端到端测试用时约 8.28 秒 |
| 共享环（含尾部填充） | 提交 50,592 字节，完成 18,448 字节，两个环都发生回绕 |

[原生插件和队列结果](evidence/2026-12-13/tahoe-metal/passed.json)、[跨机图像及 Aqua 回归](evidence/2026-12-13/tahoe-metal/graphics.json)、[Windows 构建和回归摘要](evidence/2026-12-13/tahoe-metal/build.json)。`gpu_ns` 是累计命令执行时长，不能用来代表传输延迟或桌面刷新率。此早期版本的 RGFX07 只接受每条命令缓冲区内一次填充或一次拷贝，以及上游队列自动附加的栅栏操作。

使用下方 SSH 构建流程准备好 `guest-host` 和 `vgpu-guest` 后，运行以下命令。脚本从固定上游提交导出源码，在测试机的独立临时目录编译，取回产物及哈希，结束后清理远端目录。运行时不需要 sudo。

```powershell
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 scripts\tahoe_metal.py --user "$GuestUser" --host-key "$ExpectedHostKey"
```

系统级接入仍需提供有效的图形加速器服务。上游 `guest/bundle/src/RgfxMetalDevice.mm` 的 `initWithAcceleratorPort:` 首先让 IOGPU 基类打开设备，再通过 IOServiceOpen 取到用户客户端并协商特性、创建上下文。当前没有可供它打开的服务。普通应用的系统 Metal 设备和 WindowServer 加速必须另行验收。

## Tahoe 设备进程和共享队列

在 `b6e368c` 的干净检出上，RGFX06 绘制和长序列各启动两个 macOS 进程。应用进程用 C++ 编码器生成命令。设备进程运行上游 `reims_vgpu_graphics::Device`，核对寄存器标识与协议版本，经控制环授权两段存储、创建队列、处理门铃，最后销毁队列并关闭上下文。设备进程把队列实际交出的命令发往 Windows，使用 `CompletionPoster` 把 Windows 返回的提交和完成事件分别写入完成环。

共享映射仅覆盖 **Tahoe 内的两个进程**。映射文件创建后立即移除目录项，进程通过继承的文件描述符访问，最后一个进程退出后释放。图像和命令放入共享区，进程间的本地套接字传递启动信息、门铃、通知及回执。跨虚拟机仍用 SSH 双向标准流。当前每次等待一条命令完成才提交下一条，显示使用固定尺寸的回读图像。RGFX04 和 RGFX05 仍走直连标准流。

| 核对项 | 短序列 | 长序列 |
|---|---:|---:|
| 命令数，含开头一次填充 | 7 | 304 |
| 提交环累计字节，含填充 | 4,752 | 207,360 |
| 完成环累计字节，含填充 | 504 | 21,904 |
| 提交环 / 完成环回绕次数 | 0 / 0 | 6 / 1 |
| 逐字节比对通过的帧数 | 6 | 303 |
| 关闭上下文后剩余队列 | 0 | 0 |

[跨机原始结果](evidence/2026-12-13/tahoe-mapped/passed.json)和[构建及回归摘要](evidence/2026-12-13/tahoe-mapped/build.json)。验收同时校验进程号不同、两端累计字节数、完成序号、队列释放、图像摘要和完整像素。Windows 回环测试中曾收到 WinError 10053，现连续测试两次错误来源断开、未取得种子且监听进程仍运行，正常来源另走完整回读测试。

## Tahoe 原生开发工具

测试机已安装 Command Line Tools for Xcode 26.6，使用 Apple Clang 21.0.0 和 macOS 26.5 SDK。安装前复核 Apple Software Update 分发描述、9 个 XAR 包的签名链及 28 个条目，客体另行复核 SHA-256 和苹果签名。安装了 5 个工具及 SDK 包，跳过 4 个旧 SDK 清理包。缓存留在宿主的 `artifacts/apple-clt`，下载脚本只缓存和验证。完整 Xcode、KDK 和新的图形 kext 均未安装。

原生工具链已编译并运行 x86-64 Objective-C++ Metal 探针。另以 `-mkernel -fapple-kext` 编译 [QueueABI.cpp](guest-macos/kernel/QueueABI.cpp)，一起检查 IOKit 类型、357 个协议结构大小、23 个寄存器偏移以及环头布局。上游控制环和提交队列的用户态竞争测试各发布 100 万次，均未丢失唤醒。此检查止于 Mach-O 目标文件和用户态测试，不链接或装载内核扩展。

[安装包清单](evidence/2026-12-13/clt-26.6.json)、[安装收据与本机探针](evidence/2026-12-13/clt-installed.json)、[内核接口编译和原生队列测试记录](evidence/2026-12-13/tahoe-mapped/sdk.json)。

```powershell
python -X utf8 scripts/fetch_clt.py --workers 16
python -X utf8 scripts/fetch_clt.py --verify
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 scripts\tahoe_sdk.py --user "$GuestUser" --host-key "$ExpectedHostKey"
```

## 真实 Tahoe 客体结果

在用户新建的“开启自动登录和开启sshd后”快照之上验证。临时试引导机 MediaCheck 已从磁盘和虚拟机库移除。主机和 OpenCore 都使用第二层增量盘。

最初光盘版程序连接 VMnet8 上的宿主端口超时，未确认原因。随后用户态客户端使用 `--stdio` 直接通过 SSH 通道与 `guest-host --stdio` 通信，诊断输出写到独立的标准错误流。未更改防火墙、sudo 配置、系统安全策略或 VMX 进程。传输数字是 SSH 加密封装前的程序数据量。

| 检查 | 在 c57d808 上的观测 |
|---|---|
| RGFX06 绘制 | 3 帧几何和 3 帧纹理，客体逐帧确认，下载客体保存的像素与宿主回读比对。Aqua 会话的 AppKit 解码出 384×256 预览 |
| RGFX06 长序列 | 3 帧几何和 300 帧纹理，回传 1,822,496 字节像素，包含 59 帧零像素更新。300 帧输入与回传的 SHA-256 一致 |
| RGFX05 缓冲区 | 65 个对象复用 2 个槽，192 次 GPU 操作，129 次完整回读，共 8,454,144 字节 |
| RGFX04 队列 | 单队列 128 轮和双队列 64 轮，各 128 条命令，两端核对 GPU 时间戳 |
| 系统图形栈 | VMwareFramebuffer，显示 PCI 设备 15ad:0405，显存报告 128 MB。未发现 IOAccelerator 或 IOGPU 实例，MTLCopyAllDevices 返回 0 个设备 |

[跨机验收记录](evidence/2026-12-13/tahoe-ssh/passed.json)和[宿主回归及构建摘要](evidence/2026-12-13/tahoe-ssh/build.json)。图像由从 macOS 客体取回的 BGRA 字节编码。Aqua 的后台检查没有弹出窗口，不包含屏幕合成性能测试。

![客体从 Windows GPU 收到的几何绘制](evidence/2026-12-13/tahoe-ssh/geometry.png)

![客体收到的纹理、局部修改及复用](evidence/2026-12-13/tahoe-ssh/textures.png)

在已有宿主后端的环境中，使用独立目录构建 SSH 客户端。下面的主机公钥指纹需要预先通过独立可信渠道核实。测试器只使用当前 DHCP 租约对应的目标机，核对 Ed25519 主机公钥，在本机终端中以无回显方式接收本地账户密码。使用 SFTP 传输三个客户端并核对二进制哈希，结束后清理临时目录。图形测试本身不需要 sudo。

```powershell
& ".\scripts\build-guest.ps1" -Ssh
& ".\scripts\verify.ps1" -CheckRunningTahoe -CheckDisplay
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 scripts\tahoe_ssh.py --user "$GuestUser" --host-key "$ExpectedHostKey"
```

第三方驱动适配要先解决设备绑定。实机 46 个 PCI 节点里没有上游 `guest/kext/src/Info.plist` 匹配的 1234:5247。`ReimsGraphics.cpp` 的 `start` 还要映射 BAR0 并检查 RGFX 标识及协议版本。单改匹配表不能提供这些寄存器。现在设备模型由用户态服务运行，仍需将其与 macOS 的图形服务、资源生命周期和 Metal 插件接通。

## Reims 客体编码器

Windows 对照程序和 Intel macOS 用户态客户端直接编译上游 `guest/bundle/src/RgfxEncoder.cpp`。提交时由[转发适配层](guest-encoder/transport.cpp)收集完整的命令缓冲，交给 [Rust 客户端](guest-macos/src/encoder.rs)。当前只支持填充、四区域绘制和纹理采样这三种约定布局。Reims 的 IOKit、原生内存映射和系统级 Metal 插件还未接入。UEFI 保留独立 Rust 实现，便于发现两种编码的差异。

Windows 上对照了 256 组填充、256 组几何绘制和 2,048 组纹理命令，全部字节一致。使用 C++ 编码器重跑 300 帧跨进程测试，输入与读回摘要相同。Darwin 构建产生的两个 x86-64 Mach-O 目标文件和最终客户端已核对，该早期版本未在 macOS 上执行。见[本轮产物与测试记录](evidence/2026-12-13/encoder/passed.json)。

真实图形服务还有两个必须在目标系统上验证的条件。上游 `guest/kext/src/ReimsGraphics.cpp` 的 `start` 要求 IOPCIDevice，匹配表指定 1234:5247。上游 `guest/bundle/src/RgfxMetalDevice.mm` 的 `initWithAcceleratorPort:` 依赖 IOGPU 初始化及 IOKit 用户客户端。因此，仅让用户程序提交命令并不能使应用通过 `MTLCreateSystemDefaultDevice` 发现加速器。修改和验证这些组件需要具备 Xcode 和 macOS SDK 的 Mac 构建环境，以及可启动的目标客体。上游的导入与对象布局检查另需匹配版本的 KDK。

## RGFX06 返回渲染画面

Windows 宿主对相邻两次 GPU 读回计算[变化区域](guest-wire/region.rs)，返回矩形和 BGRA8 像素。第一次发送完整画面，没有变化时只发矩形头。每轮绘制完成后，[客体](guest-macos/src/surface.rs)把数据写入待显示帧，通过摘要检查后才交换画面并向宿主确认。短读、越界和摘要不符都不会覆盖上一帧。Finder 版使用 AppKit 在应用窗口显示由六帧实际读回像素组成的预览。此路径仍依赖每帧从 GPU 读回，尚未接入 WindowServer。

在 Windows 上生成单独的 `artifacts/Tahoe-Display.iso` 并检查应用内文件和执行权限。原版 `Tahoe-Probe.iso` 不会被这一构建替换。

```powershell
& ".\scripts\build-guest.ps1" -Display
& ".\scripts\verify.ps1" -CheckDisplay
```

新光盘卷标是 VGPUDISPLAY。若目标虚拟机已把 SATA 0:2 连接到该镜像，可用下文的 `tahoe_probe.py --listen` 核对六个重建摘要。若当前挂载 VMware Tools，脚本只识别介质并拒绝启动图形监听。光盘检查和客体实际执行分别记录。

命令行客户端 `vgpu-guest 宿主地址:端口 --capture 新目录 [输入帧文件]` 逐帧保存返回的 BGRA 字节。至少收到六帧时会在同一目录中生成 `display.bmp`。不传 `--capture` 的命令行客户端和原版 Finder 光盘仍使用 RGFX03。

[本次 Windows 回环验证](evidence/2026-12-13/display/display.json)分两组。短序列的六帧重建后逐字节等于宿主 GPU 回读，还验证了预览的行方向、颜色和排列。下图直接取自客户端收到的字节，第一行是三帧绘制，第二行是纹理首次上传、局部修改和复用。

![客户端重建的三帧几何图案](evidence/2026-12-13/display/geometry.png)

![客户端重建的三帧纹理](evidence/2026-12-13/display/textures.png)

长序列的 303 帧包括三帧几何和 300 帧纹理。整帧像素为 19,857,408 字节，实际返回 1,822,496 字节像素和 2,424 字节矩形头，59 帧没有返回像素。像素量减少 90.82%，未计入控制、确认和上传数据。比例只描述这组输入。[构建记录](evidence/2026-12-13/display/passed.json)包含 Finder 镜像和 Mach-O 的摘要。这次回环未切换虚拟机光驱，后续的 Aqua 解码结果见上文。

## RGFX05 缓冲区分配与回读

[客体缓冲区接口](guest-macos/src/buffers.rs)支持申请和归还对象、分段上传、GPU 填充、GPU 缓冲区复制、按范围读回实际字节。填充与复制由 C++ RgfxEncoder 编码。每条连接最多持有八个独立的 64 KiB 槽，逻辑长度可以更短。网络中只传对象编号和相对范围。[宿主](src/native/guest/buffers.rs)检查当前连接的对象表、长度、对齐和命令序号后再投递。收到 GPU 完成事件后才允许后续的读写和释放。归还会提交对象销毁，底层槽保留在当前设备，复用前整槽清零并分配新编号。此版本每条连接的缓冲操作按序执行。

[Windows 回环测试](scripts/buffer_test.py)将一个 64 KiB 源对象保留 64 轮。每轮上传 53 字节不对齐更新，向另一个对象复制四字节对齐的可变区间，再局部覆盖并回读整块，核对更新区和其余字节。下一轮要先确认新对象的所有字节都是零。最后回读源对象验证它仍等于预期。使用 `scripts/verify.ps1` 会运行这条路径。独立的 Intel macOS 命令行客户端为 `buffer-guest 宿主地址:端口`，它与首张 Finder 光盘上的程序分开构建。

在提交 2c176fd 上 [Windows 实测](evidence/2026-12-13/buffers/buffers.json)共创建 65 个对象，使用两个槽，提交 192 条 GPU 操作，上传 68,928 字节，回读 8,454,144 字节。另有[构建摘要](evidence/2026-12-13/buffers/passed.json)、[双队列复测](evidence/2026-12-13/buffers/queues.json)、[300 帧回环](evidence/2026-12-13/buffers/stream.json)和[UEFI 客体回归](evidence/2026-12-13/buffers/draw.json)。UEFI 路径仍使用 RGFX03，当时 Intel macOS 的 buffer-guest 仅完成交叉编译及 Mach-O 头检查，后续已在客体通过。

## RGFX04 双队列提交

[独立客户端](guest-macos/src/bin/queue-guest.rs)通过 C++ RgfxEncoder 给两个队列分别编码 64 KiB 填充。每轮将两个命令缓冲一起发出。[宿主](src/native/guest/queues.rs)先检查两条命令的目标、编号、长度和操作，再投递到两个提交环。完成环轮询可以交错推进，客户端按队列号、轮号和命令对象识别消息。每个队列只有一条在途命令。宿主收到对应完成事件后逐字节核对该队列的独立缓冲，客体校验两个事件、时间戳和末尾八字节样本。下一轮需等本轮两个队列都确认完成。

使用 `scripts/verify.ps1` 会编译 Windows 客户端并运行[同等工作量比较](scripts/queue_test.py)。四组均提交 4,096 次，前 32 次预热，后 4,064 次计入吞吐。记录的轮次耗时包含编码、传输、提交、GPU 执行、宿主回读与客体响应校验。双队列每轮两条命令，单队列每轮一条。程序统计先观察到哪个完成事件，该顺序受轮询次序影响，不能单独证明物理 GPU 并行执行。

本机在新 Tahoe 测试机准备安装时做了[四组 Windows 回环测量](evidence/2026-12-13/queues/queues.json)。单队列每秒完成 5,121 和 5,750 条命令，双队列为 8,402 和 8,414 条。双队列每轮耗时中位数分别为 209 和 218 微秒，高于单队列的 178 和 149 微秒。两条命令共用一次往返提高了这项测试的总吞吐。每个完成环至少回绕六次，四组共核对 1 GiB 填充结果。数据不代表跨虚拟机带宽或帧率。

[验证记录](evidence/2026-12-13/queues/passed.json)使用 a2052ab，另附独立交叉构建的 Darwin 客户端摘要。新宿主也通过了[原 RGFX03 的 UEFI 跨机回归](evidence/2026-12-13/queues/wire.json)，没有改变首张 Finder 光盘的协议。

在安装完成的测试机中需要独立使用 x86-64 Mach-O `target/guest/x86_64-apple-darwin/release/queue-guest`。运行方式为 `queue-guest 宿主地址:端口 队列数 轮数`，每次运行前启动一次 `guest-host 种子 --listen 宿主地址:端口 --peer 客体地址`。该命令行程序与已挂载的 Finder 客户端分开，原光盘继续使用 RGFX03。

## RGFX03 纹理试验

![三帧 GPU 实际回读，依次为整帧、局部修改、无变化时复用](evidence/2026-12-13/texture/texture.png)

UEFI 客体先提交一次填充、三帧几何绘制，再提交三帧纹理采样。第一次传 65,536 字节 BGRA8 数据；第二次仅更改 (39, 51) 起的 37×23 个像素，传 3,404 字节；第三次不传像素。每次还要传 8 字节的矩形描述和 Reims 命令，前两帧分别有 696 字节命令，最后一帧有 568 字节命令。第三次依然执行绘制和纹理读回，输出 SHA-256 与第二次相同，分别收到独立的完成事件。

Reims 的 displayPresentVertex 和 displayPresentFragment 经 Vulkan 采样保留在宿主的同一张源纹理。上传时，宿主把紧密排列的像素写入按整行对齐的暂存区，随后执行缓冲到纹理的复制。无变化时跳过上传，直接采样。这个结果只说明资源可以跨帧复用，未实现 macOS 与 Windows 共用显存。当前固定为 128×128、单在途批次，完成之前不会复用暂存块。逐帧回读和串口速度都不适合用作桌面帧率预测。

- [六帧原始摘要和时间戳](evidence/2026-12-13/texture/draw.json)与[执行记录及产物哈希](evidence/2026-12-13/texture/passed.json)。
- [独立的 300 帧 Windows 回环试验](evidence/2026-12-13/texture/stream.json)逐字节比较原始输入和 GPU 回读。在该输入中，实际传送 1,625,888 字节像素，整帧传送需要 19,660,800 字节。该统计不含命令、帧头和回复。
- [客户端更新区域计算](guest-macos/src/texture.rs)取所有变化像素的外接矩形。测试覆盖了仅末像素透明度变化、奇数宽度、跨环回绕、重复画面和全帧变化。

## 已跑通的路径

```text
新建的 WireProbe 虚拟机
  UEFI x86-64 客体生成一条填充命令、三帧几何绘制和三帧纹理采样
    → VMware 虚拟 COM1 → Windows 本地命名管道
    → guest-host.exe 核对对象、序号、操作和范围
    → Reims 宿主库的提交环、门铃、真实 Vulkan 设备
    ← CB_SUBMITTED
    ← CB_COMPLETE 和 8 字节的填充样本或整帧摘要
  客体核对事件顺序、对象、状态及回读结果，回复确认后关机
```

第一版 RGFX01 在四次冷启动中验证了 GPU 缓冲填充。第二版 RGFX02 保留第一条 104 字节填充命令，随后由客体按运行种子和序号生成三帧图形请求。每帧传输 896 字节的原生 Reims 命令和 16 字节的颜色。宿主只接收约定的命令序列。串口用于验证执行顺序和数据正确性，未用于评估交互帧率。

![按原始 GPU 读回数据从左到右排列的三帧](evidence/2026-12-13/draw/readback.png)

每帧有四个剪裁矩形和四次三角形绘制。[图形管线](src/native/render.rs)加载上游 Reims 自带的 depth_denormals.metallib，使用 cover 和 paint 两个 Metal 函数。GPU 将 BGRA8 纹理复制到 64 KiB 回读缓冲区，宿主收到完成事件后检查每个像素。客体按自己的预期画面检查 64 位摘要。[独立 Python 校验](scripts/verify_draw.py)另行按行构造预期字节，复核原始数据和日志，直接用读回字节编码预览。测试中没有在 macOS 内调用 Metal API。

- [第二版构建哈希和来回消息](evidence/2026-12-13/draw/passed.json)、[逐帧摘要、GPU 时间和 VMware 日志摘录](evidence/2026-12-13/draw/draw.json)。时间值是 GPU 开始与结束时间戳之差，不含传输和完整回读。
- [客体绘制编码](guest-wire/draw.rs)与[上游结构对照测试](src/native/render_checks.rs)。后者检查全部 256 种输入值下的操作顺序、范围、资源编号和画面覆盖。

- [客体共用编码及事件核对](guest-wire/packet.rs)、[UEFI 探针](guest-probe/src/main.rs)、[macOS 用户态探针](guest-macos/src/main.rs)。
- [宿主通道](src/bin/guest-host.rs)、[命令校验和回复](src/native/guest.rs)、[Reims 设备和队列](src/native.rs)。
- [初次验收的哈希、结果和日志摘录](evidence/2026-12-13/checks.json)及[跨进程采样结果](evidence/2026-12-13/transport.json)。原始工作目录下的 artifacts 不入库。

## 构建和验证

环境为 Windows x64、PowerShell 7、Python 3.13、Git 2.56、Visual Studio 18 Enterprise、Rust 1.100 MSVC、CMake、Ninja、Vulkan 驱动及 Workstation 26.0.1。[GuestEncoder.sln](GuestEncoder.sln) 通过 [build-encoder.ps1](scripts/build-encoder.ps1) 调用 devenv.com 重建 Release|x64。启用 Darwin 时同一项目还用 Zig 生成 macOS 静态库。Rust 项目使用 Cargo，构建 SDL 依赖时使用 Ninja。独立克隆的代码放在根目录的 OC4VM、open-vm-tools、reims-vgpu 和 metal2vulkan 下。[bootstrap.ps1](scripts/bootstrap.ps1) 固定各自提交，遇到不同版本会保留检出并退出。

```powershell
& ".\scripts\bootstrap.ps1"
& ".\scripts\build-reims.ps1"
& ".\scripts\build-guest.ps1"
& ".\scripts\verify.ps1" -WithWireVM
```

- `build-guest.ps1` 在 artifacts 下创建独立 Python 环境，生成 x86-64 Mach-O、Windows 对照程序、UEFI 客体和只读客户端光盘。交叉构建有找不到 xcrun 的警告。已检查 Mach-O 头、dyld 和 libSystem 加载项，实际运行仍须由 macOS 核验。
- 默认验证使用 NVIDIA 和 Intel 两个设备名过滤器。仅有一种设备时可指定 `-Gpu NVIDIA`。Reims 设备库另行选择 GPU，不能凭显卡列表断言每条测试都使用独显。
- `-WithWireVM` 只操作 `F:\Virtual Machines\VMware-vGPU-WireProbe`。测试机没有网卡，具有 1 vCPU、512 MiB 内存及 32 MiB FAT16 启动盘。若启动盘经外部改动，脚本拒绝覆盖。
- [验证脚本](scripts/verify.ps1) 在 artifacts 下建立独立目录，全部检查成功才写入 passed.json。启用 `-CheckTahoe` 会额外核对未启动的 Tahoe 初始文件。首次开机后磁盘和 NVRAM 会变化，该项只适用于初始状态。

## Tahoe 测试机

2026-12-13 10:47:38 创建了[关机快照](evidence/2026-12-13/offline/cold-snapshot.json) `Tahoe-26.7.3-Pre-VMware-Tools-20261213`，保存系统盘和 OpenCore 的状态，目录增加 66,092,052 字节。快照后已实际从增量盘引导至本地登录界面。运行检查会核对两条磁盘链的父文件名和 CID。遇到 `vmrun list` 漏报时，还会核实匹配 VMX 路径的进程和活动锁。

已卸下 SATA 0:1 离线安装盘。`D:\系统光盘` 中的同名 IMG、VMDK、JSON 是一组完整介质，原始安装包另存于项目下载缓存。以下两条命令用于复核迁移后的介质。

```powershell
python -X utf8 scripts\offline_media.py --verify --directory "D:\系统光盘"
python -X utf8 scripts\check_install_hash.py --directory "D:\系统光盘"
```

### 首次建机流程

[准备脚本](scripts/prepare_tahoe.py) 使用 [OC4VM 3.0.1](https://github.com/DrDonk/OC4VM/releases/tag/3.0.1) 的 Intel 模板和随包的 recoveryOS 下载工具。它校验发布包、恢复镜像和 92 个分块，展开恢复盘，检查主备 GPT 和 VMware 磁盘链。只对已核验的恢复镜像格式和摘要开放，Apple 更换下载内容时需要重新核实。它没有代替用户接受许可、安装系统或创建账号。

```powershell
python -X utf8 scripts\prepare_tahoe.py
python -X utf8 scripts\prepare_tahoe.py --verify
```

本机已在 `F:\Virtual Machines\VMware-vGPU-Tahoe26` 建好测试机，不要重复创建。已经先建虚拟机的情况下，可用 `--attach-client` 在首次开机前将客户端光盘挂到 SATA 0:2。系统盘为模板的 500 GiB 稀疏盘，容量会随写入增长。恢复盘在 SATA 0:1，OpenCore 由模板的虚拟 USB 磁盘加载。恢复环境为 26.6.2 (25G83)，[Apple 公布的 26.7.3](https://support.apple.com/en-us/149719) 晚于该恢复版本。最终系统版本须以安装后的 sw_vers 和 Apple 更新目录为准。安装环境需符合[苹果 Tahoe 使用许可](https://www.apple.com/legal/sla/docs/macOSTahoe.pdf)。

### 完整包和离线安装盘

本次安装由用户在新测试机的恢复环境启动盘内脚本。09:00 开始大规模读写，09:06、09:17、09:18、09:19 客体依次请求重启。09:23 已实际看到中文设置助理的“选择国家或地区”。[引导时间、磁盘增长与观察记录](evidence/2026-12-13/offline/setup-assistant.json)只对应新测试机，安装包的版本与新系统实测版本分开记录。已走到首次设置时无需再运行安装脚本。

2026-12-13 已在新测试机完成一次离线盘引导。启动前核对了 [Apple 签名和每个分块](evidence/2026-12-13/offline/hash-check.json)以及 [GPT 镜像位置与摘要](evidence/2026-12-13/offline/Tahoe-26.7.3-25G342.json)。[本次运行记录](evidence/2026-12-13/offline/tahoe-runtime.json)显示 OpenCore 启动，SATA 0:1 使用独立非持久模式。恢复环境的磁盘工具显示以下宗卷。

| 宗卷 | 实际观察 |
| --- | --- |
| Installer | Mac OS 扩展，容量 18.69 GB，已用 18.39 GB，挂载于 `/Volumes/Installer` |
| Macintosh HD | APFS，容量 536.66 GB，挂载于 `/Volumes/Macintosh HD`。容量为客体虚拟容量，宿主 F 盘当时实际剩余 52.4 GiB |
| RECOVERY、OPENCORE、VGPUPROBE | 分别提供恢复系统、启动管理器和客户端光盘 |

恢复系统是 26.6.2（25G83），安装包是 26.7.3（25G342），安装结果须由新系统中的 `sw_vers` 确定。[本轮运行检查与产物摘要](evidence/2026-12-13/offline/passed.json)对应源码 a268a02，路径已相对项目根目录保存。[300 帧读回](evidence/2026-12-13/offline/stream.json)在 Windows 回环中完成，输入和输出摘要一致。macOS 客户端和系统 Metal 的结果需要另行获取。

Windows 侧从 [Apple 软件更新服务器](https://swcdn.apple.com/content/downloads/02/21/142-54128-A_OWMUBNYT6S/xlorkwl2msc8dgn34ayr8dk2jm8xka68z3/InstallAssistant.pkg) 下载 Intel Tahoe 26.7.3（25G342，产品号 142-54128）。[下载器](scripts/fetch_full.py) 支持分段续传，重复执行会检查已有分块。已预分配的文件大小不能用来判断进度。每块都要通过 Apple 完整性清单中的 SHA-256，整包回读时还核对 XAR 目录摘要。镜像版本和清单摘要固定，分块一致性检查不代替 macOS 对安装包签名的验证。

[制盘工具](offline-media/src/main.rs) 复用 [reims-util 的 GPT、HFS+ 和 FAT32 实现](https://github.com/steelbrain/reims-util#offline-installers)。需要先按上文准备 OC4VM 和恢复环境。已有其他下载任务时不要重复启动主任务。以下命令只在目标机目录中新建镜像及描述文件，不改变开机配置。

```powershell
& ".\scripts\bootstrap.ps1"
python -X utf8 scripts\fetch_full.py --workers 16
cargo build --locked --release --manifest-path offline-media/Cargo.toml --target-dir target/media
python -X utf8 scripts\offline_media.py
python -X utf8 scripts\offline_media.py --verify
python -X utf8 scripts\check_install_hash.py
```

[独立复核](scripts/check_install_hash.py) 使用 Git for Windows 附带的 OpenSSL 和 [Apple PKI](https://www.apple.com/certificateauthority/) 发布的 Apple Inc. 根证书检查 Software Update 证书链、XAR 目录签名和归档条目摘要。它还会对照原始文件，复核镜像里的全部安装包和恢复分块，最后计算整盘 SHA-256。若本地存在苹果更新目录缓存 `artifacts/offline/catalog.gz`，还会比对该产品记录。脚本不做在线吊销查询。换盘前会检查此轮结果并重新计算镜像摘要。

离线盘内包含原始安装包。下面的第一条命令会从 GPT、HFS+ 目录读取位置并独立核对完整包。若本地已不再保留下载缓存，可在空间充足时用第二条命令还原 `artifacts/offline/InstallAssistant.pkg` 并复核分块及 XAR 目录摘要。已有同名包或下载分段时会退出。

```powershell
python -X utf8 scripts\fetch_full.py --check-image "D:\系统光盘\Tahoe-26.7.3-25G342.img"
python -X utf8 scripts\fetch_full.py --from-image "D:\系统光盘\Tahoe-26.7.3-25G342.img"
```

安装介质由同目录下的 `Tahoe-26.7.3-25G342.vmdk` 和 `.img` 组成。前者描述磁盘，后者保存 GPT、HFS+ 安装卷和 FAT32 恢复卷。镜像内的安装包与 BaseSystem.dmg 会逐块回读，另用 Python 解析主备 GPT、HFS+ 目录和 FAT32 簇链，用 VMware 检查磁盘链。可选的 `python -X utf8 scripts\boot_check.py` 创建一台单独的、无网卡和系统盘的试引导机，使用相同的恢复环境和小型 HFS+ 卷，不含完整安装包。启动它只能验证引导与挂载。

使用完整盘时，先运行 `& ".\scripts\build-guest.ps1" -Finder` 生成双击版客户端光盘。在新 Tahoe 测试机正常关机、没有挂起状态和活动锁时，运行 `python -X utf8 scripts\attach_offline.py` 检查，追加 `--apply` 备份配置并切换 SATA 0:1 和 0:2。原来的安装介质仍保留。禁止在其他机器或有数据的磁盘上使用该流程。

OpenCore 启动后，恢复工具的“重新安装”选项走联网流程。离线安装需在本次已同意 [Tahoe 许可](https://www.apple.com/legal/sla/docs/macOSTahoe.pdf) 的测试机上，从恢复环境的“实用工具 → 终端”运行以下命令。请先确认目标是这台新机的空 APFS 宗卷 `Macintosh HD`。[脚本](offline-media/install-macos.sh) 不会抹盘，不会自动选择其他卷，会调用 Apple 的 installer 和 startosinstall，准备完成后将重启。

```sh
sh /Volumes/Installer/install-macos.sh
```

### VMware Tools 介质核对

新测试机在关机快照之后挂载的 `darwin.iso` 与 [VMware 冻结发行目录](https://packages.vmware.com/tools/frozen/darwin/)的 darwin.iso.sha256 一致。安装包为 12.1.1。[本地核验记录](evidence/2026-12-13/offline/darwin.json)包含 15 个 XAR 条目、安装包摘要、签名和时间戳。RSA 签名与包内公钥匹配，时间戳在 2023-09-22 签发时可验证。安装证书有效期截至 2025-05-20，宿主 OpenSSL 按当前时间验证证书链未通过，具体原因见记录。是否被目标系统信任需要由 macOS 安装器实际判定。

2026-12-13 11:13，`vmrun getGuestIPAddress` 返回 Tools 未运行。挂载光盘不能证明已安装，安装成功也不能证明系统启用 Metal。原先的关机快照及两条增量磁盘链均保留。图形测试通过 VMnet8 通信，不依赖 Tools 服务。光驱仍用于 Tools 时，单次图形测试脚本会在开启监听之前退出。

### 客体图形验证

使用当前测试机的 Finder 光盘时，可以在 Windows 端运行下列命令。第一行只核对测试机、光盘里的目标地址、VMnet8 网卡以及当前 DHCP 租约。第二行启动宿主，等待 90 秒。在此期间从新系统的 Finder 打开 VGPUPROBE 上的 VMware vGPU.app。

```powershell
& ".\artifacts\cross\Scripts\python.exe" -X utf8 scripts\tahoe_probe.py
& ".\artifacts\cross\Scripts\python.exe" -X utf8 scripts\tahoe_probe.py --listen
```

[单次接入和回读检查](scripts/tahoe_probe.py)会根据新机的虚拟网卡选择当前地址，拒绝其他来源，前后检查租约、启动记录与光盘摘要。地址匹配无法提供密码学身份认证。七次提交和确认以及六帧 GPU 回读均通过时才会保存 `artifacts/vmnet8-*/probe.json`。若在 Windows 端指定 `--loopback`，则独立验证错误来源被拒绝和本机对照程序正常完成，用 `loopback` 标记输出。本机测试不计入跨虚拟机验收。系统的原生 Metal 设备和版本仍需要检查客体弹窗或客体的 `~/Library/Logs/VMware-vGPU-Probe.log`。

安装后，宿主单次验证程序可在指定的 VMnet 私有 IPv4 地址和端口监听，连接后停止监听。只在隔离测试网使用，程序不提供联网服务身份认证，不自动更改防火墙。双击版光盘在 Finder 中打开 VMware vGPU.app，弹窗分别报告系统版本、系统 Metal 设备与外部 Reims 的执行结果。若使用命令行版光盘，客体从光盘打开 Terminal 执行下列命令，使用对应的宿主 VMnet 地址替换示例地址。光盘不可执行时把客户端复制到当前用户的目录，核验摘要后运行。

```powershell
& ".\target\release\guest-host.exe" 53 --listen "192.168.100.1:43726"
```

```sh
cd /Volumes/VGPUCLIENT
shasum -a 256 -c SHA256.txt
./vgpu-guest 192.168.100.1:43726
```

Windows 回环验证使用相同客户端源码和临时端口。两端均须报告 RGFXPASS，默认运行时宿主记录三个 DRAW 和三个 TEXTURE 事件。可给客户端传入第二个参数，指定 1 至 1,024 帧连续的无文件头 BGRA8 文件，每帧 128×128，每行 512 字节。文件帧替代默认的三帧纹理测试。此时只验证了测试程序的用户态命令路径。Reims 原有的图形服务依赖 PCI 设备、命令环和完成通知，当前尚无可替代该服务的 macOS 驱动。

## 结果和限制

| 验证项 | 已核实的结果 |
|---|---|
| [离屏绘制](src/bin/offscreen.rs) | Reims 的 displayPresentVertex 和 displayPresentFragment 经 metal2vulkan-runtime 在 RTX 4060 Laptop 和 Intel 核显上各绘制两帧，第二帧只更新 7×5，逐帧核对 49,152 字节。 |
| [本机队列](src/bin/ring.rs) | 两个队列共 8 条 GPU 填充命令通过提交与完成事件检查，随后 1,024 次 SET_SCANOUT 均逐字节一致。 |
| [进程间测试](scripts/transport_test.py) | 两个 Windows 进程通过匿名管道交换命令。分别使用内联数据与本机文件映射，10 组各 100 个样本，另有预热。每次都完整读回图像。 |
| 4 MiB 更新 | 内联数据的往返中位数为 6.538 ms，本地映射为 5.687 ms。两者均包含客户端生成数据及整帧回读。映射路径仍有拷贝，结果不能外推为 VMware 带宽、Backdoor 性能或桌面 FPS。 |
| 已知差异 | Reims 记录了 sRGB 解码、颜色转换、插值和采样精度提示。当前测试图案精确匹配，其他输入需要独立验证。早期调试版宿主 DLL 链接时有 LNK4098，验收使用的发布版无该警告。 |

后续需要在 macOS 侧实现图形服务绑定、资源创建与更新、队列异步完成、显示接管和清理。最终必须用 Metal 应用和 WindowServer 的实际行为验证加速。当前没有证据表明 VMware Backdoor 已支持自定义 GPU 回调，亦没有 Windows 与 macOS 跨虚拟机共享内存的性能数据。

研究背景见[传输方案比较](VMware-vGPU-transport.md)和[安装器通信的线程分析](VMware-Backdoor-RPC.md)。
