# Tahoe 26.7.3 主屏显示事务与设备创建顺序

最新安装版为 [1.15.2](late/passed.json)，配套 [Visual Studio 重建](final/vs-encoder.txt)、[100 轮验证](final/passed.json)、[134 项测试](final/python-all.txt)来自干净提交 `86ee00a`，本地目录 `artifacts/verify-20261214-170056-845`。复算了 16 个受检文件和三个客体复用文件的摘要。[最后状态](final/guest.json)及[诊断清单](final/diagnostics.json)属于回收重启后的新会话。实机早期失败另存，不以重启后清单替代。

本机是 VMware Workstation、Intel x86_64 客体 25G342、VMwareGfx、一个 VMwareFramebuffer。只在专用测试机的 `--primary --surface-client --defer-metal control-metal` 模式实验。PCI 标识保持 15ad:0405，不更改平台信任和系统权限。正常启动不发布实验节点。

## 建立显示对象的条件

上一版[真实主屏](../boot-trace/primary/control.json)已将控制服务、加速器与显示器配在一起。WindowServer 打开了类型 4 客户端并读取能力，但未创建可用的显示管线。对本机 IOPresentment 的设备创建路径做了版本限定的接口核对。创建时从显示管线读取能力字典，按两个带符号的 8 位数依次判断 `DisplayPipeSupported` 和 `TransactionsSupported`，均为正才进入类型 1024 的分支。本机应用对照了常量名称和 CFBoolean 的数值转换。[框架版本和实验结果](driver/framework.json)只适用于这个构建。未发布设备时普通进程的映射查询为空。

空事务、全屏后级颜色表均走原有状态机。1.15.0 起可以在关联的管线登记事务完成通知。带通知标识的请求如果没有登记端点，仍拒绝。完成回执沿用固定上游版本的 RgfxPipeNotifications，264 和 280 字节的事务在本机对应 8 和 11 个返回字。颜色操作失败、事务编号重复、新图像和未知变化不会被报告为显示完成。回执时间是同步操作完成时间，不代表扫描输出或 VBL。未实现图像平面翻转和 VBL 通知。

## 两个失败阶段

异步端点采用 IOKit 的有限排队发送接口。注册必须属于同一已绑定任务，重复注册返回忙，服务停止或释放时归还异步引用。具体见[目录驱动实现](../../../guest-macos/kernel/JKVgpuCatalog/Catalog.cpp)和 [Apple XNU 的 IOUserClient 源码](https://github.com/apple-oss-distributions/xnu/blob/main/iokit/Kernel/IOUserClient.cpp)。未得到系统实际带标识的完成请求时，不能仅凭布局检查宣称回调已在 WindowServer 上验收。

| 版本 | 观测 | 如何恢复 |
| --- | --- | --- |
| [1.15.0](driver/passed.json) | [系统日志](no-stream/capabilities.json)确认建立了类型 1024 的对象。AGDC 属性 0x921 每次输入输出都是 176 字节，驱动没有实现，返回 0xe00002c7。IOPresentment 报 0x80e，CoreDisplay 记录设备表为空，再报告 Metal 设备创建失败。八个 WindowServer 实例在相同断言退出。 | [控制器撤回](no-stream/withdraw.json)时 Metal 插件尚未发布。替代进程恢复登录。系统持有的 AGDC 拒绝卸载，旧包未被替换，见[原记录](driver/retained.json)。更新流程新增空闲检查后的重启回收。 |
| [1.15.1](upgrade/passed.json) | [调用记录](device-failed/boot/boot.ndjson)中按现有 framebuffer 模式两次返回 2059 × 1372。管线属性 0x711 的 32 次查询有 30 次成功，请求位 0x40 未实现。通知登记成功，但窗口服务在[同一断言](device-failed/assert.json)退出。 | 启动控制器发现第一个窗口服务退出便关闭连接，未等下一个进程重复尝试。[本次启动](device-failed/diagnostics.json)只有一份 WindowServer 退出报告。清理任务后[重启核对](device-failed/boot/control-release.json)。 |

[八份报告摘要](no-stream/crashes.json)与 [1.15.1 的报告](device-failed/assert.json)在 CoreDisplay 的同一位置，镜像偏移 289801，函数内偏移 2972。根据匹配 UUID 的本机构建定位到 [Display.cpp 第 3228 行](device-failed/core-display.json)，断言涉及创建 Metal 设备失败。没有假定异常中指针的具体值。两轮均发生在发布用户态插件以前。此现象与前期固件交接后遇到的启动停滞是不同事件。补齐管线查询未能消除断言，0x921 返回失败不是完整解释。

## 分阶段激活

1.15.2 将事务能力与控制节点绑定分开。开机时允许绑定和原有的同步处理，不声明已准备好事务型呈现。在同一设备提供插件、普通观察程序完成系统 Metal 复制且主屏路由与默认设备一致后，管理端才请求切换。内核要求存在实际成功的类型 5 打开记录，仅允许持有本次发布的控制连接进行一次切换。能力字典整体替换，不更换设备。独立应用用显示用户客户端的选择器 2 在前后各读取一次，验证返回的字典。设备发现、普通应用提交与窗口服务提交各自统计。

- 对照中，观察程序在服务启动前等待设备。它看见同一主屏、同一默认设备，实际提交三条命令，上传及回读各 49,152 字节，然后单独发出显示事务信号。对照[独立观察程序的结果](primary/transactions.json)、[驱动访问事件](primary/boot/boot.ndjson)和[系统注册及插件日志](primary/boot/display-service.txt)。新开能力查询可以读到开启状态，不能把它算成 WindowServer 已经重建显示对象。
- [第一次晚启用记录](split-frame/control.json)已经通过绑定、GPU 拷贝和停服检查。04-instancing 的[中间采样](split-frame/04-instancing/frame-1.png)没有通过单帧核验。使用与原版程序相同的构造公式对照第 71 和 72 步，在 222,784 个非边框像素中，205,656 个同时符合两帧，6,019 个只符合第 71 帧，11,109 个只符合第 72 帧。不能证明异常具体发生在图层、桌面合成还是异步抓屏。保留[分区记录](split-frame/04-instancing/split.json)，未用这张图作为通过证据。
- 核对显示时序的实机模式是 `--primary --surface-client --defer-metal control-metal --verify-modes`。通过 VMware Tools 切换主屏分辨率并在 finally 中恢复，三个阶段都核对 VIX 尺寸、WindowServer PID、注册表、主屏和默认设备，再进行应用测试。切换实验不修改驱动、用户态插件或平台验证。

## 复现与本地原记录

自动化会正常重启专用测试机，必要时在实验结束后再次重启以回收保留的控制服务。不要部署历史失败版 1.15.0 和 1.15.1。若系统进程退出，启动控制器会按 PID 和进程开始时间识别并立即撤回设备。这是失败记录，不能当作通过。

本轮目录均位于 `artifacts`。首次试验 `system-service-20261214-160352-296143`，修正显示表后的试验 `system-service-20261214-162029-950727`，首次分阶段试验 `system-service-20261214-163543-997155`，分辨率与主屏联合试验 `system-service-20261214-164637-469358`。三次部署依次为 `tahoe-driver/20261214-155916-050467`、`tahoe-driver/20261214-161332-470953` 和 `tahoe-driver/20261214-163045-381429`。旧节点占用时安全停止的那次尝试为 `tahoe-driver/20261214-161213-343056`。各次机器状态只对应各自的启动 UUID。

### 最终一次主屏测量

在干净提交 `1ed453f` 上执行带 `--verify-modes` 的新流程，主屏 GPU 和默认设备同为 4294968497。开启前后的能力查询由两个独立的普通进程发出。以本次启动记录的事件编号为准。

| 事件 | PID | 访问结果 |
| ---: | ---: | --- |
| 28 | 203 | WindowServer 读取显示能力，事务关闭 |
| 1340 | 1160 | 独立查询得到关闭状态 |
| 1650 | 1268 | 早启动应用成功打开类型 5，完成 GPU 拷贝 |
| 1674 | 307 | 持有发布连接的启动控制器单次开启事务 |
| 1683 | 1411 | 同一设备独立查询得到开启状态 |

[访问统计](primary/stopped.json)共 9,575 次，没有丢记录。[切换显示模式](primary/modes.json)依次为 2059 × 1372、2048 × 1280、2059 × 1372，均保持窗口进程 203 和相同主屏端口关联。实际窗口服务共有六次类型 4 关联，完成 16 个恒等颜色表事务，期间没有重新读取事务能力。未观察到属于该进程的类型 5 连接、GPU 渲染队列或事务完成回调。[系统日志](primary/boot/display-service.txt)仍记录开机创建显示接口错误 0x2005、软件合成和后续四次平台库验证拒载。模式切换未使它改用 GPU。对 0x2001、0x941 的拒绝保留，不能由此单独认定合成失败的原因。

原版 01 至 06 依次完成 113、106、142、141、144、120 帧，共 766 帧。关停时客户端统计 14 个会话。程序最初在 [06-lighting](primary/06-lighting/verification.json) 的资源检查中报错。旧验收器把最多三张常驻图层当作整个运行期间的创建数上限。该次实际累计创建四张图层和一个深度纹理，图层 234 读回十次后释放。退出时仍有三张图层，共 28 个对象已全部返还。现在按每个表面的创建、复制、释放和退出清单验证，限制峰值为四个实际的独立图层槽，并拒绝未知释放、释放后回读及回收计数不符。对同一批原始记录重新核对六个程序，不变更画面判据。06 的三张 VIX 画面与第 46、56、65 帧严格匹配。此次原命令因旧检查退出非零，控制节点回收仍按计划执行，修正后生成的 06 及控制摘要是离线重算结果。

本次开始等待桌面时曾自动附加 GDB，未能在 25 秒内完成。[VMware 事件](debug-timeout.json)可见调试连接丢失、暂停状态解除及随后继续的 SATA 操作。没有把这次计入成功采样。调整后，新串口阶段或发现新的 AHCI 端口都会推迟自动附加，相同事件的重复输出不无限延后诊断。超时保留原始输出、摘要和未确认脱离状态，不会自动重启测试机。

[回收启动时](primary/boot/debug/loaded.json)原监测器另有一次超时提示。VMware 记录中这轮只有一次调试连接，已正常恢复，无法据此断定超时发生在调试器还是主机状态查询。后续区分记录具体程序。回收重启后的两次人工采样均已脱离，见 [第一次](final/sample-1.json) 和 [第二次](final/sample-2.json)。
