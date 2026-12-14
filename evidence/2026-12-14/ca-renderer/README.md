# Tahoe x86_64 的系统 Core Animation 渲染

此轮把 [CARenderer](https://developer.apple.com/documentation/quartzcore/carenderer) 产生的图层命令接到现有系统 Metal 设备。应用只建立 CALayer 树、提供目标和源 IOSurface、清除目标并请求呈现。图层的着色器、管线选择和绘制命令由客体的 QuartzCore 生成。这里使用 [CARenderer 的 Metal 初始化入口](https://developer.apple.com/documentation/quartzcore/carenderer/init%28mtltexture%3Aoptions%3A%29-1cr0b)和 SDK 的 `kCARendererMetalCommandQueue`，由调用者在同一队列排入呈现。合成客户端是登录用户的独立进程。WindowServer 是否自己用 GPU 要用它本身的设备与队列记录判断。

## 实测定位

- `system-service-20261214-184514-007680` 复用上一轮已验收的驱动和服务，独立的 96 × 96 双图层客户端在第一次调用 render 时 [SIGABRT](diagnosis/baseline-frames.json)。[统一日志](diagnosis/baseline-events.txt)报告创建管线失败，调用栈进入 QuartzCore 的 MetalContext。受影响进程是临时 `ca`，未在 WindowServer 内执行诊断代码。
- 在同一测试程序加载的本项目设备实现中临时记录了 [管线描述](diagnosis/desc.json)。首条请求来自 `default.metallib`。旧路径没有为 URL 加载的函数建立宿主库，`library_bytes` 为零。使用 Reims 自带的文件读取与通用 AIR 切片选择后，客体 QuartzCore 的文件大小为 160,153,248 字节，本次需要的切片为 1,618,272 字节。只在运行中把选中的切片传给本机 Reims，证据不含 Apple 着色器二进制。
- [大库首次通过](diagnosis/biglib/host.txt)后，3,248 字节的 525 类型管线消息[超出旧长度限制](diagnosis/biglib-events.txt)。该管线有 5 项顶点常量、60 项片元常量、1 条顶点布局和 4 个属性。放行长度仍不足以绘制，必须按序校验标签、常量的实际类型及宽度、属性偏移和混合设置。
- [真实命令序列](diagnosis/ops.json)在视口之后还有裁剪、片元缓冲、顶点缓冲、索引绘制、管线切换和缓冲偏移调整。旧版只支持一次绘制。接通多次绘制后，加入 IOSurface 的[首轮](diagnosis/photo1.json)又发现未实现的采样器创建。随后[实际请求](diagnosis/photo2.json)还需要渲染目标的片元屏障和片元缓冲偏移。
- [无预热的 640 × 384 实验](diagnosis/photo3.json)进程返回零，但[第零帧](diagnosis/photo3/0.png)只有背景，未通过完整画面要求。该帧有一次索引绘制，后续四帧各有四次。最终程序显式记录一次不呈现的预热，然后要求每一幅呈现帧均有四次绘制，其中三次开启混合。未丢弃任何已呈现帧。尚未证明首次冷绘制能在任何负载下直接完整呈现。
- 第一次正式联合运行 `system-service-20261214-190833-641053` 在错误恢复试验之前先启动了合成客户端。[原验收检查](order/rejected.json)按预期拒绝。更正执行顺序后从干净检出重建，保留先前的失败记录。

## 协议与能力边界

- 发送端使用 `RGFXM7`。原有握手仍可用。新客户端先向服务查询 `JKLIB1`。操作 11 每次在两个 32 位字段后携带至多 65,536 字节的建库消息，两个字段分别是整条消息长度和本块起点。限制每连接一条连续消息、总长 8 MiB、首块包含真实的 Reims 库头。中途不接受其他请求，最终块才产生建库结果。Windows 在原缓冲池之外单独授权中转区与确认页，核对 `LIBRARY_FROM_REGION` 的拷贝标记和实际设备应答。
- [设备实现](../../../guest-metal/Device.mm)复用 Reims 的 RgfxLibrary、RgfxFunction、RgfxSampler 和 RgfxRenderPipelineState。[客体传输](../../../guest-metal/WindowTransport.hpp)对队列做边界和资源检查。宿主[对象表](../../../guest-wire/metal.rs)区分普通绘制和以视口开头的连续索引绘制。[实际最大索引检查](../../../src/native/guest/buffers/arguments.rs)在 GPU 提交前按托管内容核对每个顶点缓冲的范围。继续使用经过验证的 IOSurface 上传和 op9 回读，未更换 VMware 的显示设备。
- 当前合成通道支持 1 个颜色附件、全幅视口、有界裁剪、已初始化的保留内容、三角形索引、单个片元采样器记录和预乘源覆盖混合。仅支持已实现的顶点属性、函数常量及缓冲布局。有其他渲染状态、复杂图层效果、文本、视频或计算任务的应用不能由本次结果推断。8 MiB 为该项目的传输上限。
- [客户端](../../../guest-metal/CoreAnimation.m)绘制 1920 × 1080 窗口，包含背景、1280 × 768 的源图和两个半透明覆盖层。第四幅更新底图。第一幅准备时与第四幅各传 3,932,160 字节，其余重复使用不变的源表面。五次完整 GPU 回读共 41,472,000 字节，合计 80 个回复块。每次呈现后都等宿主完成 VIX 取样才开始下一幅。CPU 端按行和列独立生成图像，校验源图翻转、预乘混合、回读摘要和整幅实际桌面 RGB，误差界为零。测试包含预热和取样等待，不能由此推算桌面帧率。

## 跨登录主屏

`system-service-20261214-191213-417742` 的普通应用在登录前完成三次 GPU 拷贝。[主屏](primary/boot-gpu.json)与默认设备同为 4294968498。独立进程 1201 直接通过 `CGDirectDisplayCopyCurrentMetalDevice(CGMainDisplayID())` 取得它。[Windows 日志](primary/host.txt)中的队列 7 对应[服务日志](primary/provider.txt)中的同一 PID。输出共 16 次提交，1 次预热和 5 次可见合成产生 21 次索引绘制，15 次启用混合。其余提交为目标清除及呈现前回读。[五帧联合验收](primary/animation/verified.json)与[原版示例 103 帧测试](primary/verification.json)分别核验。

[登录项进程核对](primary/clients.json)在同一启动会话内进行。Dock 附加组件 PID 930、Spotlight PID 931 各自建立了类型 5 连接并在独立队列传入 1,250,960 字节的库。停服前分别记录到 2 和 6 次提交请求。没有这些进程各自的合成绘制回执，不能将其算作已呈现的帧。该轮[资源诊断](primary/client-events.json)为空。

[驱动记录](primary/boot/study.json)中，WindowServer PID 203 只有类型 0 和 4 的连接，没有类型 5 和自己的 GPU 队列。记录里有 [56 条平台加载拒绝](primary/boot/display-service.txt)和[软件合成](primary/boot/composition.json)。本轮验证了 Apple Core Animation 的合成命令可以在 Reims 执行，未解决 WindowServer 的平台加载条件。后续仍需在不改变系统验证策略的前提下实现真正的窗口服务提交与显示。

## 原构建 13b4b93 的复现记录

以下为原始实验参数。使用当前版本时请按最后一节改用更新后的构建。两条主屏命令复用当时通过的 `system-service-20261214-191028-495516`，移机或重建后替换为实际生成的目录名。第一次主屏命令在登录前建立服务，启动和清理均可能重启。第二次使用登录后发布的路径。执行时需要测试机账号的正常身份验证。

```powershell
$python = '.\artifacts\ssh-env\Scripts\python.exe'
$config = Get-Content -LiteralPath '.\artifacts\cua-guest\connection.json' -Raw | ConvertFrom-Json
$service = @('-X','utf8','-u','scripts/tahoe_system_service.py','--user',$config.user,'--host-key',$config.host_key)
& $python @service --pci --slots 4 --seconds 18 --verify-queues --verify-isolation --verify-views --verify-primitive --verify-core-animation
& $python @service --primary --surface-client --defer-metal control-metal --prelogin --slots 4 --seconds 56 --verify-hotplug --verify-queues --verify-views --verify-core-animation --verify-primitive --build system-service-20261214-191028-495516
& $python @service --primary --surface-client --verify-hotplug --verify-queues --verify-core-animation --verify-views --verify-primitive --verify-arguments --verify-instancing --verify-depth --slots 4 --seconds 76 --build system-service-20261214-191028-495516
& $python -X utf8 -m unittest discover -s scripts -p test_core_animation.py
```

[默认设备一次完整回归](online/stopped.json)来自 `system-service-20261214-191028-495516`，代码 `13b4b93`。故障隔离、双队列、托管纹理、合成和原版窗口 88 帧通过。第一次六示例主屏联合运行 `system-service-20261214-191654-518465` 的 [CARenderer 画面](depth-rejected/animation/verified.json)已经全部一致，完整命令仍返回失败。[透视示例第 53 帧](depth-rejected/05-perspective/pixel.json)的回读摘要与 VIX 相符，屏幕像素 (294,132) 对应两个重叠面，独立公式算出的 D16 深度为 65127.274844 和 65126.509568，两者按 CPU 实现取整后同为 65127。屏幕取了第二个面的颜色。还没有证明深度舍入是唯一原因，未修改颜色或深度比较标准。

同一轮 [光照第二幅](depth-rejected/06-lighting/frame-1.png)不能匹配任何完整回读帧。按 CPU 参考模型独立比较第 80 至 91 步的[异常采样行](depth-rejected/06-lighting/lighting-analysis.json)，与第 87 步的差异只出现在纵坐标不大于 356 的采样行，与第 88 步的差异只出现在纵坐标不小于 359 的采样行。符合混合两个相邻时刻的现象，无法独立判定混合发生在显示、传输还是采样阶段。未更改验收条件，两个反例均加入拒绝测试。

同一组源码与二进制未作更改，继续用上面的联合命令跑完整主屏回归。`system-service-20261214-192212-614199` 的[正式结果](combined/summary.json)中，12 个会话均已回收，主屏设备为 4294968549。六个 Apple 示例分别绘制 101、96、138、134、134、172 帧。透视三幅实际画面分别对应第 54、73、92 帧，光照三幅分别对应第 60、79、97 帧。这些采样通过了独立 CPU 检查，不表示前一次反例已消失。

| 路径 | 系统入口 | 提交进程 | 当前设备 ID | 证据 |
| --- | --- | ---: | ---: | --- |
| 在线 | 系统默认设备 | 5142 | 4294970727 | [5 幅](online/animation/verified.json) |
| 跨登录 | CGMainDisplayID | 1201 | 4294968498 | [5 幅](primary/animation/verified.json) |
| 六示例联合 | CGMainDisplayID | 1091 | 4294968549 | [5 幅](combined/animation/verified.json) |

三个成功会话中的每一组都与各自独立生成的 CPU 参考完全一致。组间按同一索引比较，RGB 与 BGRA 摘要相同。每组都核验五幅 1920 × 1080 画面，合计 31,104,000 个窗口像素。另一次联合运行的反例仍独立保存。预热、清除、显示回读以及其他进程队列中的操作未计为这五次可见图层合成。

## 重建后的验证

前述三条路径是提交 `13b4b93` 的结果。提交 `fd1247f` 将实机回归接入脚本后，macOS 交叉目标上的 Clippy 报告新索引记录的字段未被旧转发器读取，[保留了诊断](final/darwin-before.txt)。`d479dc5` 改为在共享代码上直接使用解析后的记录核对索引区间和首顶点，Windows 再按真实最大索引检查整段访问。没有停用编译告警。另在停服时记录后台进程身份，分别统计空命令、空 blit、清除、绘制和带视口的合成绘制。若没有这些细分统计，不能只凭收到队列提交就将其归为桌面合成。

[重新构建的默认设备验收](release-online/stopped.json)在 `system-service-20261214-193139-451963` 完成，15 个会话，六个[原版应用](release-online/summary.json)共绘制 732 帧。随后 `system-service-20261214-193403-217334` 使用同一宿主和客体构建，[再次跨登录](release-primary/boot-gpu.json)成功。PID 1185 取得主屏设备 4294968514。每帧仍有 4 次索引绘制，3 次混合，两张输出 IOSurface 交替使用。新构建的两组画面和旧构建的逐帧摘要均相同。

[本次进程与回收明细](release-primary/stopped.json)由脚本直接记录。系统队列归属由客体服务取得的对端 PID 和 UID、应用在运行时的进程名、[宿主队列](release-primary/host.txt)和[客体服务](release-primary/provider.txt)回执相互核对。活动统计只覆盖本驱动的本次队列。

| 进程 | PID | 对应服务槽位 | 提交 | 空命令 | 绘制 | 图层绘制 | GPU 计时 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 系统 CARenderer 客户端 | 1185 | 7 | 16 | 0 | 21 | 21 | 28,562,784 ns |
| com.apple.dock.extra | 919 | 5 | 2 | 2 | 0 | 0 | 0 ns |
| Spotlight | 920 | 2 | 6 | 6 | 0 | 0 | 0 ns |
| WindowServer | 203 | 未建立 | 0 | 0 | 0 | 0 | 无此进程的回执 |

指标覆盖整个应用队列。28,562,784 ns 包含清除、预热、合成和读回相关 GPU 工作，不能用来估算刷新率。两项后台服务都成功载入一个库，未创建绘制管线。[窗口服务加载记录](release-primary/boot/display-service.txt)与[软件合成记录](release-primary/boot/composition.json)仍表明系统目标尚未达成。

可在根目录用以下命令复现实机路径。PowerShell 的 `$python` 和 `$service` 定义见上文。本机产物保存在忽略目录内，重建后使用第一条实际生成的构建目录，并核对两次运行时的宿主摘要。

```powershell
& $python @service --pci --slots 4 --seconds 18 --verify-queues --verify-isolation --verify-views --verify-primitive --verify-core-animation --verify-arguments --verify-instancing --verify-depth
& $python @service --primary --surface-client --defer-metal control-metal --prelogin --slots 4 --seconds 56 --verify-hotplug --verify-queues --verify-views --verify-core-animation --verify-primitive --build system-service-20261214-193139-451963
```

在干净检出 `f64a9aa` 上重跑 [devenv.com 重建](final/vs-encoder.txt)、[100 轮传输检查与实时环境验证](final/passed.json)、[Darwin Clippy](final/darwin-clippy.txt)、[11 项 Core Animation 重放](final/core-animation.txt)和[完整 162 项 Python 测试](final/python-all.txt)，均通过。复核了 16 个文件和 3 个可复用的客体产物的摘要。完整构建目录为 `artifacts/verify-20261214-193847-232`。当前主屏回归入口与系统加载验证需要分开验收。

[清理后](final/guest.json)四个 kext 均按磁盘包、辅助内核集合和实际加载版本核对，桌面已登录，未留下临时驱动插件、发布节点、服务任务或本次引导的相关诊断报告。启动调试只监听回环 48864。串口[第 35 至 40 次交接](final/boots.json)未出现 Lilu 机型重试。加上[之前的连续记录](../prelogin/stall/series.json)，提前提供原有板卡值后已连续 19 次没有这一重试。个别阶段缺行仍视为未知，不能凭此排除后续启动故障。
