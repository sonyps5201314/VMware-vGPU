# Tahoe 启动等待与登录前 GPU 提交

本目录按同一台 Intel Tahoe 的启动 UUID、串口交接时间和进程编号核对。VMX 进程为 39412。串口引导时间按 UTC 记录，Windows 文件名按 UTC+8，客体统一日志为 UTC−8。所有原始目录位于本机 Git 忽略的 `artifacts` 下。未归档完整串口、用户配置、第三方二进制、原始崩溃文件或应用缓冲内容。

## 17:13 发生的停滞

- `system-service-20261214-171304-956000` 的一次暖重启中，串口显示交接时间 09:13:37 UTC。[冻结记录](stall/halt.json)中 XNU 已输出内核版本，宿主尚未记录任何 SATA 端口恢复。连续 18 次交接没有出现相同重试。第 19 次在快照时有 100,150 条 Lilu 机型信息重试，至复位前总计 107,447 条。完整串口按引导边界统计见[时间线](stall/series.json)。CPU、主盘等标记偶有串口缺行，单条缺失不能归因。
- [五次采样清单](stall/summary.json)中两次来自手动采样，三次来自自动等待流程。每次均取得 4 个 vCPU 的状态并脱离。[17:14:01](stall/20261214-171401-979087.frames.json) 与 [17:15:41](stall/20261214-171541-915945.frames.json) 两份独立记录有同一对 Lilu 返回点，归一化调用点偏移为 `0x14510`、`0x9283`。[现场只读核对](stall/gdb-check.txt)确认装入的 Mach-O UUID 与磁盘 Lilu 1.7.2 一致，机型字段有值，主板字段缺失。调用链和串口消息共同指向 [BaseDeviceInfo::updateModelInfo](https://github.com/acidanthera/Lilu/blob/1.7.2/Lilu/Sources/kern_devinfo.cpp#L509-L589) 等待主板信息。没有项目 kext 已进入 start 的迹象。无法用这组证据断言此前两次没有现场的故障相同，也不能用其他启动的 kext 地址替代本轮地址。
- 调试器只读采样。确认停滞、保留现场后在 17:18:43 对专用测试机[手工硬复位一次](stall/reset.json)。[恢复后](stall/healthy-board.json)设备树根节点具有 VMware 原始主板型号，EFI 早期节点缺该字段。[变更](stall/board-on.json)只在 OpenCore 的 [DataHub](https://github.com/acidanthera/OpenCorePkg/blob/master/Docs/Configuration.tex#L5180-L5186) 提前发布同一个主板值，未改机型及 SMBIOS。[首次重启](stall/post-board.json)和[最新记录](stall/final-board.json)均能读到，根主板与机型摘要不变。见[调试与单独撤回](../../../scripts/tahoe_debug.md)。
- [重启恢复后的首次服务尝试](before/provider.txt)由 launchd 使用普通账号运行，登录前开启原窗口返回 `0xe00002c1`。这发生在系统已经能够 SSH 连接时，与此前的机型重试分属两个阶段。

## 一次性窗口

[1.16.0](driver/passed.json) 和 [1.16.1](driver-161/passed.json) 都在这台专用机通过标准部署流程。[驱动](../../../guest-macos/kernel/JKVgpuCatalog/BootChannel.hpp)限制为本次管理连接预先登记的普通账号，只分配一个独立窗口。只读查询连接不持有窗口。停止启动授权后不再接受新启动连接。1.16.1 仍允许原任务、原账号在同一个连接上取得原描述符以解除映射。可对照 [XNU 的解除映射路径](https://github.com/apple-oss-distributions/xnu/blob/main/iokit/Kernel/IOUserClient.cpp#L4622-L4650)。

| 试验 | 结论 |
| --- | --- |
| [1.16.0 在线](online-160/stopped.json) | `system-service-20261214-173623-017591`，双队列和原版 01 窗口像素通过，106 帧。 |
| [1.16.0 跨登录](first-window/progress.json) | `system-service-20261214-173753-988447`，登录前 PID 491 完成 3 次 GPU 提交，读写各 49,152 字节。登录后在同一设备 4294968522 绘制 134 帧。缺少最终 MUX_CLOSED，服务验收失败。 |
| [1.16.1 首次在线尝试](timeout/error.json) | `system-service-20261214-175351-399207`，编译成功，Aqua 首次枚举超过旧的 10 秒等待。没有足够证据区分启动慢与退出慢。 |
| [1.16.1 在线](online-161/stopped.json) | `system-service-20261214-175800-755125`，等待上限改为 45 秒，保留完整输出和进程退出两个条件。双队列及 91 帧绘图通过。 |
| [1.16.1 保护性停服](guard/partial.json) | `system-service-20261214-175926-478548`，非零退出。普通程序 PID 481 已在桌面登录前提交。登录时有两个客户端提前断开，未激活事务。窗口释放且保护区正确。 |
| [独立 Swift 客户端](swift/stopped.json) | `system-service-20261214-180646-858033`，两个 SwiftUI 窗口和一次 852,978 字节托管上传都正常退出，未复现登录期断开。三个空提交的 GPU 计时都是 0，不能据此认定 SwiftUI 进行了 GPU 绘制。 |
| [1.16.1 队列隔离](isolation/stopped.json) | `system-service-20261214-180927-550611`，两种失败及同槽位复用、原队列存活、双队列和 96 帧绘图通过。 |

[第一轮跨登录](first-window/others.json)中 17 次取消对应 Dock 附加组件及 Spotlight，均记录到相同退出状态。没有这些 PID 的崩溃报告。另一个 Spotlight 进程的 SIGABRT 不能据此算作这 17 次的死因。第二轮[保护性停服](guard/provider.txt)中，两次最后一条已接受请求均为操作 3、65,548 字节、0 次提交。[两个退出状态](guard/terminated.txt)和 [0 份对应报告](guard/app-reports.json)单独保留。退出状态与传输层的退出码 6 相容，不能单凭此确定执行位置。

[控制服务拓扑](guard/online-status.json)和[显示服务日志](guard/display-service.txt)表明，同一主屏加速器已被配对。观察进程的类型 5 打开在访问记录第 31 个事件，窗口服务的类型 4 打开在第 42 个。WindowServer PID 203 未打开类型 5，系统拒绝其加载非平台插件，且有[软件合成记录](guard/composition.json)。本轮只验证了启动授权仍有效时窗口的映射与解除，未覆盖授权收回后的解除。脚本原先在失败清理中继续检查事务信号，最后的异常掩盖了最先发生的连线中断。现将失败清理与成功验收分开，仍要求回收无残留，失败绝不输出通过回执。

## 线性纹理的首个拒绝点

`system-service-20261214-181048-303305` 在 [1.16.1 跨登录复查](control-decline/partial.json)中以 PID 492 完成三次登录前 GPU 提交，随后按保护条件停止。两位消费者的[统一日志](control-decline/client-events.json)先后出现 `JKGPU_CONTROL_DECLINED type=520 bytes=104` 和申请 65,536 字节托管缓冲失败。后者出现在连接已失效之后。类型 520 是 [Reims 的 RGFX_CMD_TEXTURE_FROM_BUFFER](../../../reims-vgpu/crates/reims-vgpu-graphics/include/reims_graphics_wire.h#L8841-L8862)，长度和私有纹理创建消息相同。旧版传输层只接受后一种类型。该记录证明当前一轮的拒绝点，早前没有同级日志的进程仍无法逐个确认。

`468d02f` 在 Mac 上保留 Reims 的 MTLBuffer 纹理创建入口，Windows 按消息类型校验源对象、描述、资源号、偏移、行跨度及生命周期，再交给 Reims。托管内存更新经原有同步路径送到 Windows，后端实际注册的是共享存储。受理单层、非多重采样的部分托管纹理。整图回读限 BGRA8/RGBA8 二维纹理，目标缓冲区必须独立。并未实现完整 Metal 采样、渲染目标或其他线性纹理形式。

[独立回归](view/stopped.json) `system-service-20261214-182032-606061` 使用 [BufferView.m](../../../guest-metal/BufferView.m)，直接从系统设备的托管缓冲建立纹理。先整块更新再创建视图，第二次只更新源图区域，保持同一视图。源偏移 256，行跨度 512，目标行跨度 256。两次分别核对 61 × 41 个 BGRA 像素，即各 10,004 个有效字节。包含行填充的回读共 20,992 字节，上传共 86,528 字节。11 个对象全部释放，宿主与应用 GPU 计时同为 16,704 ns。双队列回归和未改动的 Apple 原版 01 绘制 109 帧、VIX 核色通过。两组数据对应不同进程。

## 持久连接和停服

`system-service-20261214-182204-321012` 首次把线性视图带入[登录试验](held/progress.json)。登录后新增两条服务连接。两条队列的 [Windows 记录](held/host.txt)合计建立 10 个 BGRA8、128 × 128、每行 512 字节的托管视图。普通测试进程还独立建立一个偏移 256 的视图。后台连接未出现上一轮的 `MUX_DISCONNECT` 或 [JKGPU 拒绝](held/client-events.json)，保持连接直至测试结束。主屏链路已开启显示事务，原版程序绘制了 107 帧。旧服务等待所有应用自行退出，收到停服命令后仍有两条连接。确认测试队列已结束后仅[停止本次 Windows 测试后端](held/drain.json)，原命令非零退出。未终止客体系统进程。启动服务及插件已回收，保留控制节点在[正常重启后清除](held/boot/control-release.json)。本轮不计为成功验收。

`07c799f` 为持有一次性启动窗口的服务增加了停服时的主动回收。停止接入后留两秒让应用自行结束。在途请求仍须收完应答，空闲连接通过已有单队列取消机制回收宿主资源。记录 `MUX_RETIRE`、`MUX_RETIRED` 和 `LIVE_RELEASE cancelled=1`，保留与正常完成 `MUX_DONE` 的区别。主屏样本、登录前观察客户端、双队列和线性视图程序均需自己的正常完成记录。启动服务外的常规连接不改变退出策略。

[新构建的在线回归](recheck/stopped.json)来自 `system-service-20261214-182953-922234`。共 7 个会话，原版窗口 103 帧，双队列、故障隔离、纹理视图和 VIX 核色均通过。

## 跨登录完整验收

命令运行在 `07c799f` 上，目录为 `system-service-20261214-183141-396584`，退出码 0。测试前先用在线命令准备同一宿主机的已验收构建。复用本机产物的命令如下，仅用于文中专用测试机，启动和清理各正常重启一次。

```powershell
$python = '.\artifacts\ssh-env\Scripts\python.exe'
$config = Get-Content -LiteralPath '.\artifacts\cua-guest\connection.json' -Raw | ConvertFrom-Json
& $python -X utf8 -u scripts/tahoe_system_service.py --user $config.user --host-key $config.host_key --primary --defer-metal control-metal --surface-client --prelogin --verify-hotplug --verify-primitive --slots 4 --seconds 32 --verify-queues --build system-service-20261214-182953-922234 --verify-views
& $python -X utf8 -m unittest discover -s scripts -p test_prelogin.py
```

[登录前观察者](primary/boot-gpu.json)在控制台 UID 0、没有已登录用户时用系统 API 收到设备通知，PID 506 的 3 次 GPU 拷贝在 02:33:31 客体时间完成，上传和回读各 49,152 字节，GPU 用时 25,120 ns。桌面已登录的首次采样在 02:33:52。两次检查是观察时刻，不能据其差值断定实际登录时间。窗口服务进程在测试观察者之前已存在。记录中的“早于”比较的是这台加速器的打开事件，不能解释为早于窗口服务进程本身启动。

- [主屏记录](primary/stopped.json)中，默认设备与主屏 ID 同为 4294968518。双队列完成 612 次提交，普通视图程序两次核对 10,004 个图像字节。Apple 原版应用共绘制了 111 帧，VIX 采样帧通过[颜色与回读核验](primary/verification.json)。
- [服务日志](primary/provider.txt)和[宿主回执](primary/host.txt)中共六个连接。四个测试程序正常退出。PID 883 和 888 各自持有的后台队列在服务显式停服后都以 pending=0 开始回收，收到相应的两条取消确认。两者共成功创建 10 个 128 × 128 托管纹理视图。不能从队列提交数推导两者进行了多少次绘图。
- [访问记录](primary/boot/boot.ndjson)的 2,568 个事件没有丢失和未完成项。PID 573 在第 28 个事件映射，在事务激活后第 2,568 个事件取得解除映射所需的描述符。MUX_CLOSED 同时确认释放和保护区完好。发布连接在 02:34:34.672 关闭。之后 [Spotlight 的 14 次 64 KiB 申请](primary/client-events.json)均被拒绝，首末两次分别晚约 2.084 秒和 14.578 秒。已撤回的临时设备无法继续满足后续请求，尚未验证后台应用的无缝热移除和恢复。
- [图形控制记录](primary/control.json)中，观察客户端第 31 个事件成功打开类型 5，WindowServer 第 42 个事件打开类型 4，第 45 个事件读取一次尚未开启的事务能力。事务在第 1,081 个事件启用，独立查询在第 1,152 个事件确认。窗口服务没有重查，没有类型 5 连接和渲染队列。[平台校验拒载](primary/boot/display-service.txt)出现 56 条日志，仍为[软件合成](primary/boot/composition.json)。提前完成 GPU 提交未解决受信任插件问题。保留平台验证。不能在此设备创建失败的条件下重新启用 1.15.0、1.15.1 曾引起断言的启动顺序。
- [控制节点回收](primary/boot/control-release.json)后，启动 UUID 变更为 `7B0AEFA9-3885-44C6-9948-D12186537F1D`。[测试机状态](primary/after.json)已无临时设备、插件或任务。提前发布原主板信息后的第 22 至 34 次交接均到达目录驱动，均未见机型重试。该样本量不能排除未来复发。

## 最终回归

干净提交 `5f7f59c` 在 `artifacts/verify-20261214-183723-119` 完成 [devenv.com 重建](final/vs-encoder.txt)、[100 轮传输与显示检查](final/passed.json)及 [151 项 Python 测试](final/python-all.txt)。其中包括 [17 项开机、会话与纹理检查](final/prelogin.txt)。全部 16 个产物以及在线复用构建的 3 个客体文件在回归后重新计算 SHA-256 并比对成功。[调试通道](final/debug.json)、[主板字段](final/board.json)、[系统服务状态](final/guest.json)和[诊断清单](final/diagnostics.json)均按最后的启动会话读取。
