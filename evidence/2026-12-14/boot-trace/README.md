# Intel Tahoe 的启动调试和图形控制服务

最终核对使用干净提交 `07a4744`，原始目录 `artifacts/verify-20261214-154515-564`。[VS 构建](final/vs-encoder.txt)和 [100 轮验证](final/passed.json)成功，复算 16 个构建产物及 3 个客体文件的摘要。[Python 122 项](final/python-all.txt)通过，包括[调试通道 12 项](final/boot-trace.txt)和[图形控制 5 项](final/graphics-control.txt)。[调试接口](final/debug.json)只在本机监听，串口累计记下七次交接。[最终桌面](final/guest.json)已登录且解锁，临时图形任务及设备已移除，[诊断清单](final/diagnostics.json)未见本次启动新增崩溃。

## 启动停滞

[1.7.0 的旧记录](../ioaccel-surface/driver/stall.json)和这次 1.14.0 更新都出现过固件交接后长时间等不到系统启动的现象。这两次都早于本次调试通道启用。没有当时的 CPU 栈，无法归因于自研驱动、OpenCore、其加载的其他模块或者操作系统。最后一次停滞时尚未主动请求创建图形控制节点。

- 同一 VMX PID 7612 的[连续启动时间](earlier/boots.json)取自 VMware 日志。前 20 次固件交接后首次 AHCI COMRESET 分别在 1.037 至 4.781 秒之间。这次约 549 秒内未见相应记录，Tools 心跳未再推进。只说明 Workstation 在记录窗口内没有观测到这一操作。控制台进度条由[80 个亮像素](earlier/first.jpg)缓慢变化到[104 个](earlier/last.jpg)，无法从进度条判断执行到哪段代码。
- [正常重启请求](earlier/reset-soft.json)等候 75 秒后超时，[暂停再恢复](earlier/refresh.json)成功但未恢复客体启动。核实 VMX、活动磁盘链、系统批准记录后[硬重置一次](earlier/reset-hard.json)，[恢复记录](earlier/recovery.json)显示同一 VMX 进程在下一次固件交接后 1.034 秒开始 AHCI 操作。[原发布任务](upgrade-140/passed.json)随后验收 1.14.0 通过。硬重置仅用于本次异常恢复，自动脚本不会执行它。
- [新版本发布](upgrade-141/passed.json)使用 `bf02bbb`，版本 1.14.1，目录驱动 UUID `31F0C7E0-37BD-31B8-A65B-306457A10EA5`。批准重启时，[Windows 端自动采样](upgrade-141/debug/20261214-151743-003189.json)已能看到四个 CPU，当时未进入可核实的 XNU 上下文，保留原始地址。后续[内核索引](upgrade-141/debug/loaded.json)和[本次实际加载](warm.json)对应同一启动。第一版重解析器错误地尝试为固件样本查找 XNU 符号，导致更新提示误报。修正后在该次启动重新生成了 loaded.json，原始寄存器及发布记录未改写。

## 可重新核验的通道

[真实早期调用栈](primary/boot/debug/20261214-154135-999580.frames.json)来自最后一次回收重启。采样时 [XNU 和 CPU 标记](primary/boot/debug/20261214-154135-999580.json)已出现，串口尚未见启动盘或项目驱动标记。第三个线程从 IOWorkLoop 经 IOTimerEventSource 执行到 IOUSBHostFamily 偏移 0x234dd，随后是 IOLog 和串口输出。此处的扩展偏移采用返回地址前一字节计算，精度为模块级。桌面登录后使用同次启动 UUID 的[模块表和引导信息](primary/boot/debug/loaded.json)重新解析。这个成功启动的样本只说明有关代码当时在运行。

运行说明见[启动调试](../../../scripts/tahoe_debug.md)。冷启动前通过正常关机释放配置，保留原活动盘。只修改 [OpenCore 的日志和参数](config.json)与 [VMX 的串口和本地调试项](vmx.json)。完整的原始配置、串口和本地符号缓存不纳入版本控制。

- [首次冷启动](cold-meta.json)在尚未登录时使用 Windows GDB 读取到四个 CPU 的[早期位置](cold/early-pc.json)。其中一个位于 AppleAHCIPort 模块内，未获得该模块的确切函数名。这个样本来自一次成功启动。
- [冷启动](cold/frames.json)、[驱动升级](warm/frames.json)、[发布控制服务](control-boot/frames.json)使用不同的引导偏移。三组样本的四个 CPU 均处在 `machine_idle`，可沿帧指针回到 `processor_idle`、`idle_thread` 和 `call_continuation`。这是正常空闲对照，不构成卡死现场。目录中的 sample.txt 保留 GDB 脱离回执，sample.json 记录当时的寄存器、返回地址及串口阶段，layout.json 记录对应 UUID 和布局。
- [内核布局](warm/layout.json)按 `kern.uuid`、磁盘 Mach-O 和 BootKC 的 `com.apple.kernel` 比对。这个版本中，启动集合地址与独立内核文件相差 0xe8000，另有每次启动的实际偏移。以函数起点和文本符号相交的方式标注 XNU，剥离名称的函数留空。项目 kext 对照辅助集合、已加载模块和磁盘文件的 UUID。没有函数起点表时，扩展的邻近符号只作定位参考。未安装完整 KDK，不能据此还原所有源码行及睡眠线程。

## 图形控制服务

1.14.0 在 VMware PCI 控制器下按需提供继承自 AppleGraphicsDeviceControl 的服务，复用锁定的 Reims 声明和显示表布局。保持真实的 `15ad:0405`。未修改平台验证、设备身份和第三方仓库。使用的是上游对特定版本的接口声明，未取得其他系统版本的兼容性证明。

- [1.14.0 在线测试](online-140/progress.json)曾拒绝带输入的显示表查询。1.14.1 在输出尺寸完全符合时允许这一请求。[新版控制请求](online-141/progress.json)中 0x980 的 0/220、220/220 两种输入输出组合均有成功结果。两轮在线测试最初都漏取子节点属性。后续从完整 I/O Registry 树获取。
- 控制服务没有随在线加速器消失。即使按 [IOService 终止选项](https://github.com/apple-oss-distributions/xnu/blob/main/iokit/IOKit/IOService.h)指定 kIOServiceRequired，实际服务仍[拒绝在线终止](online-141/retirement.json)。因此 `control-metal` 是独立实验模式，结束时先撤回加速器，经检查只清理自己的文件，然后正常重启并再次核对设备树。未改变常规服务默认模式。
- 第一次主屏试验已[由 GPUWrangler 配对](retained/boot/display-service.txt)。原清理过程相互等待，留下临时插件。核对所属启动、签名、文件哈希和图形任务清单后[补做清理](retained/plugin-cleanup.json)。这一轮保留失败记录，未计作端到端通过。

## 主屏验收和未解决项

在 `68d473f` 的[主屏会话](partial-frame/stopped.json)中，图形服务和控制节点已经按顺序撤销。[第一幅 06-lighting 取样](partial-frame/06-lighting/frame.png)未能匹配完整回读帧，整轮不计通过。与[上一轮第 61 帧](retained/06-lighting/frame.png)相比，两次运行前 176 帧的 GPU 摘要逐一相同，而两张图的差异包含 4,481 个像素，均在 y=210 到 251。按 CPU 公式对这些点单独核对，除 34 个轮廓点外，4,447 个均与第 62 帧的颜色相差不超过 1。[诊断数据](partial-frame/comparison.json)支持桌面取样跨帧的解释。尚未确定发生在图层、系统合成还是 VIX 取样，保留原图及[反例](partial-frame/mismatch.json)。

`cb25c5a` 在每次透视和光照截图前后计数，未改变整帧验收要求。[新一轮结果](primary/stopped.json)使用相同的后端和相同的原版应用。先验证热插拔、两条命令队列、故障隔离及深度与大缓冲对照，然后原版 01 至 06 分别绘制 105、102、135、132、148、120 帧，共 742 帧。[06 的三个采样](primary/06-lighting/verification.json)分别匹配第 46、56、65 帧。14 个会话全部释放。第一次登录前的两组自动采样经随后生成的[本轮符号索引](primary/debug/loaded.json)确认属于同次启动。原始配置和完整符号表留在本地。

- [GPU 注册](primary/boot/display-service.txt)和[控制结果](primary/control.json)均显示 PCI、AGDC、加速器和主屏同组，JKInitFlags 为 7。WindowServer 成功读取 0x980 的 220 字节显示表，发出的四个 0x2001 写入未被支持。系统还请求了 0x941 和双向 44 字节的属性 1。[访问计数](primary/boot/study.json)共 9,352 次，未丢记录。未据此推断某个缺失属性就是失败根因。
- CoreDisplay 仍报告找不到显示管线。[系统日志](primary/boot/composition.json)记录软件合成，WindowServer 有四次平台库拒载。该进程的类型 5 打开次数与[GPU 渲染队列](primary/summary.json)仍为零。桌面 GPU 合成未实现。
- [驱动服务退出](primary/boot/removed.json)时已确认无加速器和应用残留。另一次[受控重启](primary/boot/control-release.json)后控制节点也已消失。两次的启动 UUID 必须分别核对。

本机原始目录在 `artifacts` 下。异常启动和 1.14.0 发布为 `pipe-status-20261214-143327-268289`、`tahoe-driver/20261214-144017-598491`，1.14.1 发布为 `tahoe-driver/20261214-151620-824385`，调试对照为 `tahoe-boot-trace-20261214-150021-774845`。两次在线控制实验依次为 `control-online-20261214-145725-876717` 和 `control-online-20261214-152006-127635`。三次主屏试验依次为 `system-service-20261214-152240-910308`、`system-service-20261214-152802-142108`、`system-service-20261214-153451-798147`。冷启动的上游程序集和客体工具由项目原有规则构建，未改变第三方仓库。
