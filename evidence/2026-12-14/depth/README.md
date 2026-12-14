# 实机深度、托管大缓冲和原版透视与光照

测试环境为 Windows 宿主机、VMware Workstation 和 Intel x86_64 Tahoe 26.7.3。沿用已经通过系统批准的目录驱动 1.13.2。此轮变动集中在客体 Metal 用户态、协议、Windows 端和验收脚本。

## 开发中出现的四个问题

| 阶段 | 本地 artifacts 目录 | 证据和处理 |
| --- | --- | --- |
| 原始程序 | `system-service-20261214-135239-848095` | [着色器构建断言](before/05-perspective/client.txt)发生在原版 05 第 450 行。旧版管线不支持深度附件。本次启动 [操作前](baseline/diagnostics.json) 无诊断，随后多出 [一份 05 的崩溃记录](before/diagnostics.json)。 |
| 已有画面但未启用比较 | `system-service-20261214-135704-146633` | [宿主记录](state-missing/host.txt)显示 134 帧都清除了深度附件，但状态数、Less 比较和写入均为零。Tahoe 默认给出[非空的正反面模板描述](baseline/defaults.txt)。旧判断错误地拒绝了两面均不改变模板值的默认描述。 |
| 状态修正 | `system-service-20261214-135918-422872` | [127 帧](state-fixed/host.txt)的比较和写入都生效。[两个格式的独立对照](state-fixed/order.txt)逐像素验证。 |
| 窗口尺寸与遮挡 | `system-service-20261214-140648-096314` | 旧脚本等待 512 宽的窗口，但 06 的[实际窗口](occluded/06-lighting/size.json)是 1024 × 1056。修正尺寸后，原应用共提交 111 帧。[VIX 现场](occluded/06-lighting-full/frame.png)被系统设置和前面的崩溃提示遮挡，不能用作通过证据。关闭对应提示，按 PID 核实程序路径并将目标窗口提到前台后重新验收。 |

其中 state-missing、state-fixed 和 occluded 都是未提交的开发过程。仅将下面两次干净检出的结果用于验收。采集程序从上游 LearnMetalCPP 提交 `a445632927e036b9e10ffa577c6876028092d9af` 归档源码并在 Mac 上编译。两个示例各自在失败和通过时的可执行文件 SHA-256 相同。

## 独立校验

- [DepthOrder.m](../../../guest-metal/DepthOrder.m) 对 Depth16Unorm 和 Depth32Float 各测试六次。覆盖近物优先、关闭深度写入、Always 比较、保存近物深度、加载原深度并更换颜色、清除深度。每项核对 256 × 128 个 IOSurface 像素，共 393,216 个。宿主还要确认十次清除、两次保存和对应的状态切换。
- [LargeBuffer.m](../../../guest-metal/LargeBuffer.m) 通过共享缓冲分别复制 1,048,576、600,004 和 65,540 字节。每次检查完整目标，包括未写部分，共 3,145,728 字节。整块走 op9，两次部分复制走 op4。在超过 1 MiB 时拒绝创建。另由原版光照应用实测三个 384,000 字节的托管实例缓冲，每次修改分六段上传。
- [回读和桌面对照](../../../scripts/verify_metalcpp_triangle.py)保留 VIX 原图及 RGB 摘要。仅在计算 BGRA 对照摘要时，用预期清屏色替代 AppKit 的一像素边线和四个 20 × 20 的圆角区域，要求回读日志中恰好有一帧与它完全匹配。三次采样必须对应严格递增的帧号。
- [CPU 对照](../../../scripts/metal_reference.py)按该帧的浮点角度、实例位置和法线独立重建立方体投影、背面剔除、D16 深度比较、漫反射和 sRGB。距边框 20 像素的内部区域中，05 按 2 像素间距，06 按 3 像素间距采样。轮廓 0.01 像素以内的点单独计数，要求不足 1%。其余采样点的背景必须完全相同，前景各通道误差不得超过 1。轮廓排除不适用于上面的帧摘要对照。

## 实机结果

[在线模式](online/stopped.json)为 `system-service-20261214-141615-156235`，源码 `a62ee00`，仅验证系统默认设备，未关联主屏。05 与 06 分别绘制了 128、114 帧。原始 verification.json 为帧摘要和计数结果。加入 CPU 对照后，使用同一批原始数据重新计算的结果分别保存在 [05](online/05-perspective/cpu.json) 和 [06](online/06-lighting/cpu.json)。

[重启后主屏](primary/stopped.json)为 `system-service-20261214-141840-883414`，脚本 `8c952eb` 复用上面的客体插件和 GPU 服务，逐一核验产物摘要。系统默认设备、主屏和提前订阅的应用都取得同一编号 4294968499。14 个客户端会话包括故障对照，均已回收。六个示例共提交 766 帧。

| 原版程序 | 绘制次数 | VIX 取样 |
| --- | ---: | --- |
| [01-primitive](primary/verification.json) | 116 | 静态三角形 |
| [02-argbuffers](primary/02-argbuffers/verification.json) | 105 | 静态参数缓冲三角形 |
| [03-animation](primary/03-animation/verification.json) | 144 | 第 59、78、102 帧 |
| [04-instancing](primary/04-instancing/verification.json) | 144 | 第 58、78、100 帧 |
| [05-perspective](primary/05-perspective/verification.json) | 139 | 第 58、75、94 帧 |
| [06-lighting](primary/06-lighting/verification.json) | 118 | 第 42、51、61 帧 |

[深度读写](primary/order.txt)、[大缓冲拷贝](primary/bulk.txt)、[Windows 端统计](primary/host.txt)和[应用所属队列](primary/provider.txt)一同核对。验收脚本为 [test_metal_depth.py](../../../scripts/test_metal_depth.py)。

[图层回归](drawable/passed.json)为 `tahoe-drawable-20261214-142625-113443`，与上述服务使用相同的 guest-host.exe。24 幅 VIX 画面共 16,329,438 像素通过。1080p 同图对照在两组预热后保留十二组，op4 和 op9 中位数为 113.099 和 37.988 毫秒，op9 在其中十组更快。属于本次实测，包含传输和调度波动。

[窗口服务记录](primary/summary.json)显示五次恒等颜色事务，未写硬件颜色表，类型 5 打开和渲染队列均为零。[启动日志](primary/boot/composition.json)报告软件合成，[系统验证日志](primary/boot/display-service.txt)显示 WindowServer 无法加载当前用户态插件。kext 的系统批准没有改变此条件。[清理后](primary/after.json)桌面已登录，无测试节点及临时任务，[本次启动诊断](primary/diagnostics.json)无新增系统和用户崩溃。

## 发布和构建

- `ae01dd1` 使用已核验的 Tahoe 连接配置实测同版 [catalog deploy](../cua-deploy/repeat.json)，原始目录 `artifacts/tahoe-driver/20261214-142532-062612`。重建结果和 1.13.2 的[批准记录](../cua-deploy/deploy.json)逐文件相符，一次即观察到已加载，未再提交系统请求或重启。
- `42d4eb0` 在干净工作树运行 `verify.ps1 -Loops 100 -CheckRunningTahoe -CheckDisplay`，本地记录 `artifacts/verify-20261214-142838-496`。保留[构建摘要](final/build.json)、[VS 重建](final/encoder.txt)、[自动审批回归](final/release.txt)、[图形回归](final/depth.txt)、[全部 Python 测试](final/python.txt)。复核全部 16 个构建产物和复用的三个客体文件的 SHA-256。主屏 05 和 06 的独立 CPU 对照各核对 167,045 和 321,688 个采样点。图层回归的 24 幅 VIX 记录与[上一版](../argument-buffers/drawable/passed.json)逐幅一致。
- [最终客体状态](final/guest.json)和[诊断清单](final/diagnostics.json)对应启动会话 9893BFFF-5A3A-4DE3-B813-AB5D387E4E87。
