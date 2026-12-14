# VMware-vGPU 续接 · 2026-12-14 系统 Metal 服务

原交接的 15 个文件已核对并继承，大图层与 op9 已完成。不再恢复旧补丁。系统默认 Metal 设备和主显示器设备均已在实机上用于绘图。WindowServer 本身的 GPU 合成仍未通过。后文按阶段保留旧记录，旧 UUID、旧命令和旧结论只适用于当时的条件。

## 主屏原生显示控制与输出

- 当前目录驱动 1.17.0，UUID `DEB53E1C-7BDB-355C-A450-FEA1BFCCCF30`。专用 Tahoe 使用脚本正常批准和重启，[部署记录](evidence/2026-12-14/display-output/driver/passed.json)。原 1.16.1 构建清单已单独保存。调试与串口仍启用。
- 新的 `--display-output` 需配合主屏模式使用。驱动把已提交的线性显示颜色状态与 WindowServer 的实际刷新进度配对，仅发布状态，不导出桌面内容。普通应用继续使用原回读。首轮 [2059 × 1372 全屏验证](evidence/2026-12-14/display-output/initial-primary/animation/verified.json)已通过。只有应用在这条路径生成图层，不能用颜色事务证明窗口服务已经硬件合成桌面。
- 最新源码 `d0fabe7`，宿主文件 SHA-256 为 `f43ba3ad44c69cec9b770d354ab2c908326b6d7992b18be306cff4fdc721182a`，当前可复用构建为 `system-service-20261214-201121-120346`。RGFXM9 用独立的主屏颜色控制通道，`--verify-output-reuse` 核对跨进程复用。完整命令和限制见[本轮说明](evidence/2026-12-14/display-output/README.md)。
- 已通过双进程主屏试验 `system-service-20261214-201237-578233`。WindowServer 203 的第 5 代颜色表在应用队列建立前完成主屏配置，两条独立队列复用同一应答。全屏十幅共 28,249,480 像素通过。四个连接和启动任务均已清理。WindowServer 自身类型 5 连接及渲染队列仍为零，目标未完成。按用户要求本轮结束后暂停。

## 19:40 Apple Core Animation 实际合成与主屏回归

- 最新协议 RGFXM7。Windows 的 `guest-host.exe` 对应 `d479dc5`，SHA-256 为 `35c128997becd64787c2fad23ab320e4117605c7b1de162779d706f815cc20bd`。已验证系统服务构建为 `system-service-20261214-193139-451963`。前一版 `system-service-20261214-191028-495516` 对应较早的宿主文件。复现命令、范围和反例在[联合实验记录](evidence/2026-12-14/ca-renderer/README.md)。本轮无需升级目录驱动，仍为 1.16.1。Mac 侧按用户正常权限读取系统图形库，保留平台加载策略。没有修改第三方仓库、VMX 或其他虚拟机。
- `ab7b4de` 解决了独立的系统 CARenderer 在建库与管线创建时的 SIGABRT。支持 URL 库、通用 AIR 选择、8 MiB 上限的大库分块、采样器、函数常量、顶点布局、同一通道多次索引绘制与源覆盖混合。`d479dc5` 增加首元素检查及持久连接的精确完成统计。新入口 `--verify-core-animation` 需要 1 倍缩放且可容纳 1920 × 1080 窗口。客户端只建立图层、更新 IOSurface 并呈现，绘制命令由 QuartzCore 生成。第一轮未预热时出现过只有背景的画面，已保留，实测采用一次不呈现的预热。
- [最终主屏](evidence/2026-12-14/ca-renderer/release-primary/animation/verified.json)由 PID 1185 使用显示设备 4294968514。五幅实际画面每幅通过 2,073,600 个 RGB 像素及完整 BGRA 摘要核验。16 次提交含预热、图层合成、清除和回读。21 次索引绘制中 15 次为混合。新的[登录队列证据](evidence/2026-12-14/ca-renderer/release-primary/stopped.json)说明 Dock 附加组件和 Spotlight 虽然各自加载了库，提交的 2 和 6 条命令全是空命令。不能据此宣称它们的窗口已有 GPU 加速。
- WindowServer PID 203 仍未建立类型 5 连接和渲染队列。[系统拒载](evidence/2026-12-14/ca-renderer/release-primary/boot/display-service.txt)与[软件合成](evidence/2026-12-14/ca-renderer/release-primary/boot/composition.json)均有明确记录。当前证明了系统框架的合成命令可以由 Reims 和 Windows 硬件执行。总目标仍需满足系统进程可以正式加载驱动并发出真实桌面工作，避免把普通进程的合成结果或空命令计入窗口服务。下一步应追踪系统支持的 GPU 驱动加载条件和真实 WindowServer 的图层/显示提交，不更改系统验证策略。
- [原版六个应用的主屏联合回归](evidence/2026-12-14/ca-renderer/combined/summary.json)为 775 帧，重建后[默认设备回归](evidence/2026-12-14/ca-renderer/release-online/summary.json)为 732 帧。第一次联合运行的透视单点深度差异和光照上下两帧混合仍为[失败反例](evidence/2026-12-14/ca-renderer/depth-rejected/exit.json)，未放宽判据。
- 在干净的 `f64a9aa` 上通过 [VS 重建与 100 轮检查](evidence/2026-12-14/ca-renderer/final/passed.json)、[162 项 Python 测试](evidence/2026-12-14/ca-renderer/final/python-all.txt)。16 个构建文件和 3 个客体文件重新核对成功。[最终客体](evidence/2026-12-14/ca-renderer/final/guest.json)的引导会话为 5231D912-951C-4882-B076-991D5D1EA79F，VMX PID 39412，21 号盘链，四个驱动均正确加载。桌面已登录，插件和临时服务均已撤销。内核调试仍限制为本机 48864，最近 6 次正常引导均没有相同机型重试，修正后已连续 19 次。

## 18:40 真实卡启动的采样、登录前 GPU 和跨登录回收

- 当前专用 Tahoe 的 JKVgpuCatalog 为 1.16.1，磁盘、辅助内核集合和内核均为 `FAF8E12B-9F76-33E6-8F10-B168D2B83A22`。已用发布脚本的客体 CUA 自动批准流程更新。Windows 只监听回环调试端口 48864，串口和启动期自动采样均已启用。[调试与撤回](scripts/tahoe_debug.md)。
- 17:13 暖重启在 XNU 已输出内核版本、自研驱动启动标记出现前停滞。5 份 GDB 样本中两次命中 Lilu 1.7.2 同一调用链。扩展 UUID 已现场比对，Model 已有值，board-id 仍为空，串口重复 107,447 次机型读取。留证后只硬复位这台专用测试机一次。提前发布相同的 VMware 主板值，现在 [13 个连续引导](evidence/2026-12-14/prelogin/stall/series.json)均没有重试。两次更早的历史故障没有现场，仍不能直接归因。
- [本轮实验及完整命令](evidence/2026-12-14/prelogin/README.md)。当前可复用构建 `system-service-20261214-182953-922234`，源码 `07c799f`，宿主 guest-host.exe SHA-256 为 `ef138f383da74e773c2d4b08249d6dc457a7d51535d2ce4bd0f906f7ea5ec9a0`。旧版宿主与此构建不匹配。默认保持登录后发布。要验证跨登录路径使用文中 `--prelogin` 命令。切勿仅在旧版服务上替换插件，旧服务会等待后台程序自行退出。
- [完整跨登录](evidence/2026-12-14/prelogin/primary/boot-gpu.json)中 PID 506 在登录前完成 3 次 Windows GPU 拷贝。授权任务限定的启动窗口保留至同一进程解除映射。默认设备与主屏同为 4294968518。普通应用 111 帧、双队列 612 次提交及托管纹理两次整图回读通过。已解决系统后台组件创建 Reims 520 类型纹理时传输层拒绝的问题，保留早期断开、未能解除映射和旧版持久连接阻止停服的反例。最终六条连接有四条正常退出，两条在确认无在途请求后由服务收回。Spotlight 在撤回后仍申请旧设备的缓冲区，14 条拒绝均发生在关闭后，仍需测试设备移除通知和应用恢复行为。
- WindowServer 的类型 4 打开晚于观察客户端的类型 5 打开。窗口服务读了一次未启用的能力，后续未重查。其自身类型 5 连接和 GPU 队列仍为零，日志里有 56 条拒载与软件合成记录。继续工作的主线应是系统能正式加载的显示驱动路径、窗口服务自身提交和真实桌面合成验收。不能更改平台验证或伪造其他厂商设备。已验证更早建立普通应用的 GPU 服务仍不足以实现此目标，避免重复试验提前宣告事务能力。
- 在干净的 `5f7f59c` 上完成 [VS 重建](evidence/2026-12-14/prelogin/final/vs-encoder.txt)、[100 轮检查](evidence/2026-12-14/prelogin/final/passed.json)和 [151 项 Python 测试](evidence/2026-12-14/prelogin/final/python-all.txt)。16 个产物和 3 个可复用客体文件的摘要匹配。[最终状态](evidence/2026-12-14/prelogin/final/guest.json)对应启动 7B0AEFA9-3885-44C6-9948-D12186537F1D，桌面已登录且未锁定，没有图形测试节点、任务、插件或新增诊断报告。VMX PID 39412，保留 21 号盘链。F 盘余量约 2.4 GB。未变更第三方仓库及旧开发机。

## 17:03 显示事务时序及真实窗口服务断言

- 当前已加载 JKVgpuCatalog 1.15.2，UUID `D8E90BCE-D292-389A-87A5-08CB9EA89C03`。[交接记录和原始目录索引](evidence/2026-12-14/display-completions/README.md)。宿主机和三个客体文件仍与 `system-service-20261214-141615-156235` 一致。复测在 README 的主屏命令上增加 `--defer-metal control-metal --verify-modes`，使用时长 85 秒。测试机在启动和停服后可能各重启一次。已安装的四个驱动均正常，启动调试保持启用。
- 不再使用 1.15.0 和 1.15.1。前者在开机过程中成功创建 IOPresentment 类型 1024 对象，0x921 未实现，随后在 CoreDisplay 创建设备时出现八份相同断言。后者已接受 0x921，两次报告真实的 2059 × 1372，完成 30 次 0x711 查询，仍有同一断言。首次进程退出时自动撤回已验证。两次均发生在添加 Metal 插件属性之前。实测对应 Display.cpp 第 3228 行的 Metal 设备创建失败，不是之前没有调用栈的启动停滞。详见[用户态断言归属](evidence/2026-12-14/display-completions/device-failed/core-display.json)。
- `a5c7d7a` 和 `a9d16f0` 将显示事务能力延后至实际 Metal 设备打开和主屏应用拷贝完成。在控制模式开启时只支持已处理的全屏颜色与空事务完成回执。图像平面、VBL 仍未实现。独立读取确认能力由关变开，不能据此断言系统进程使用了它。`1ed453f` 的[联合主屏](evidence/2026-12-14/display-completions/primary/stopped.json)记录 9,575 次访问，无丢失。WindowServer 进程 203 只在初始状态读取一次，模式切换前后未重查，未持有类型 5 连接和 GPU 队列。上游注册属性和单纯切换分辨率均不足以使它重建显示对象。应围绕能让系统合法加载且可在启动期提供真实 Metal 设备的架构继续，不要反复切换能力、伪造设备标识、绕过平台验证或把普通应用的 GPU 提交计入窗口服务。
- 第一次晚启用试验存在相邻帧混合的 04 样本。下一轮 06 累计四张颜色图层，先后释放和退出对象数符合实际，旧判据把累计数当成常驻数而失败。按逐资源生命周期修正后，对同一批记录离线重算了全部窗口和控制摘要，未降低画面要求。两次初始命令均非零退出，不作为无问题的在线成功。详见[原始反例](evidence/2026-12-14/display-completions/split-frame/04-instancing/split.json)和[重算结果](evidence/2026-12-14/display-completions/primary/06-lighting/verification.json)。
- `86ee00a` 的[干净重建和 100 轮检查](evidence/2026-12-14/display-completions/final/passed.json)及 [134 项 Python 测试](evidence/2026-12-14/display-completions/final/python-all.txt)通过。启动期间出现一次明确的 GDB 超时和另一次监测超时。自动采样现按新串口阶段、不同 SATA 端口和停滞时长决定是否附加，超时保留证据。此调度调整通过了离线时序测试，尚未等到真实卡死验证。[最终客体](evidence/2026-12-14/display-completions/final/guest.json)启动 0CC5DDBC-F2D6-4F9C-8B51-D249F126F8B7，VMX PID 39412。桌面已登录并解锁，临时图形设备、插件和任务均已撤销，另行两轮本机调试采样均已成功脱离。

## 15:45 启动调试通道及主屏图形控制服务

- **新会话先看[启动调试](scripts/tahoe_debug.md)。** Windows 的 VMware GDB 接口已限制为 `127.0.0.1:48864` 和 `[::1]:48864`。宿主机串口日志在 `F:\Virtual Machines\VMware-vGPU-Tahoe26\jk-tahoe-console.log`。配置和内核索引在 Git 忽略的 `artifacts/tahoe-debug`，原配置已备份。保持通道启用是为了下次偶发故障能在客体网络恢复前采集。只使用本机调试端口，不要开放远程访问。
- 若再次出现卡住，先核对 `scripts/tahoe_debug.py status`、运行 `sample --count 3` 并对照该轮 EFI、XNU、驱动启动、VMware AHCI 事件和多次各 CPU 栈。若已有交互调试器，使用现有连接。先保留证据，不能仅凭 SSH 超时或工具显示状态断定死机。脚本不会执行硬重置。此前至少两次现象没有当时的调试栈，不能作因果归属。此次 1.14.0 的批准重启发生在通道启用前，正常重启请求失败后硬重置一次，见[恢复记录](evidence/2026-12-14/boot-trace/earlier/recovery.json)。
- `bf02bbb` 已完成 1.14.1 [实机发布](evidence/2026-12-14/boot-trace/upgrade-141/passed.json)，UUID `31F0C7E0-37BD-31B8-A65B-306457A10EA5`。最终版本在目录驱动开始、注册和控制服务发布与撤销时输出阶段标记。`34563b2` 修正固件样本误报，完整记录见[调试证据](evidence/2026-12-14/boot-trace/README.md)。当前没有匹配的 KDK，使用客体自带符号和实际 BootKC 布局。跨启动的扩展地址不可套用。
- 当前仍可复用 `system-service-20261214-141615-156235` 的三个用户态产物和宿主机 guest-host.exe。新控制模式用 README 的主屏命令额外指定 `--defer-metal control-metal`。只用于专用测试机，可能在启动与结束时各重启一次。启动注册控制服务时沿用真实 PCI 标识，WindowServer 的 GPUWrangler 已将控制服务和加速器配到同一显示器。系统服务拒绝在线终止控制节点，停服时先按本次发布记录清理插件、启动任务与设备，验证归属后重启回收，不调用其他设备的终止路径。
- [当前测量](evidence/2026-12-14/boot-trace/primary/control.json)中 WindowServer 读取了显示表，类型 5 设备连接仍为零，CoreDisplay 仍报告找不到显示管线。系统拒载用户态插件，未达到系统桌面 GPU 合成目标。下一步应查清真实显示表查询之后的请求和能力协商，不能从返回值单独推定 0x2001 决定了回退。属性 1 的调用需要区分 0/44 与 44/44，保留未实现的语义和失败证据。不要伪造其他厂商设备标识或降低平台验证。

- 在干净的 `07a4744` 上通过[完整重建及 100 轮验证](evidence/2026-12-14/boot-trace/final/passed.json)和 [122 项 Python 测试](evidence/2026-12-14/boot-trace/final/python-all.txt)。[最后状态](evidence/2026-12-14/boot-trace/final/debug.json)中 VMX PID 39412，启动 7D15B804-F88B-41C5-B4FF-95B7B7428239，串口累计记录七次交接。没有临时控制服务、图形插件和加速器残留。保留 21 号盘链，后续重启需重新核实 PID、服务与引导身份。[开机阶段的一次 IOWorkLoop 栈](evidence/2026-12-14/boot-trace/primary/boot/debug/20261214-154135-999580.frames.json)经本次引导符号复核，落点经过 IOUSBHostFamily 的日志输出，来自正常启动，不能推定故障来自 USB。

## 14:31 kext 自动发布与深度、光照主屏验收

- 已将系统设置的批准和按需重启纳入 `deploy` 和 `resume`。参见[单次升级](evidence/2026-12-14/cua-deploy/deploy.json)、[中途恢复](evidence/2026-12-14/cua-release/README.md)和[使用说明](scripts/tahoe_cua.md)。`ae01dd1` 起在仓库根目录用 `& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_driver.py --driver catalog deploy` 即可。复用已核验的连接配置，密码仍只从终端交互输入。本轮[同版重复发布](evidence/2026-12-14/cua-deploy/repeat.json)重新构建并核对 JKVgpuCatalog 1.13.2，未重新安装或重启。不能据此推断其他驱动首次安装的提示已适配。
- 最新可复用的服务构建是 `system-service-20261214-141615-156235`，源码 `a62ee00`，宿主程序 SHA-256 为 `82ed640cf2d1e7c3bdb3ae640569491f658386855b315e3c5263cb9ce2ad542d`。旧版 `system-service-20261214-133301-666637` 不再匹配本机宿主。复现可采用 README 的主屏命令。源码或依赖修改后重新编译。
- `90c8ff0` 支持私有深度纹理和状态，`847861d` 将协商成功的发布设备普通缓冲上限增加至 1 MiB，最多占八个独立大槽。原有图层和小缓冲槽保留。保存了原版 05 构建断言、误拒默认模板描述造成的零写入、窗口几何假设错误和 06 画面遮挡等[失败证据和修正](evidence/2026-12-14/depth/README.md)。用 `--verify-depth` 重放两个独立应用和两个原版窗口。离线验收入口 [test_metal_depth.py](scripts/test_metal_depth.py)。
- [主屏](evidence/2026-12-14/depth/primary/stopped.json)使用 `8c952eb` 的 CPU 核验，设备 4294968499，六个原版应用分别绘制 116、105、144、144、139、118 帧。[图层回归](evidence/2026-12-14/depth/drawable/passed.json)核对 24 幅 VIX 共 16,329,438 像素。两组预热后 12 组 1080p 同图 op4 和 op9 的中位数为 113.099 和 37.988 毫秒。应用绘制仍不能证明桌面加速。[WindowServer](evidence/2026-12-14/depth/primary/summary.json) 没有类型 5 连接和 GPU 队列，[平台验证拒载](evidence/2026-12-14/depth/primary/boot/display-service.txt)并[启用软件合成](evidence/2026-12-14/depth/primary/boot/composition.json)。系统目标未完成，下一步仍需要能获系统正式加载的驱动接口及该进程真实的合成提交，不能改变平台验证。
- `42d4eb0` 上的[重建和 100 轮验证](evidence/2026-12-14/depth/final/build.json)及 [105 项 Python 测试](evidence/2026-12-14/depth/final/python.txt)通过。全部 16 个构建产物和 3 个客体文件的 SHA-256 均重新核对。[结束状态](evidence/2026-12-14/depth/final/guest.json)为启动会话 9893BFFF-5A3A-4DE3-B813-AB5D387E4E87，VMX PID 7612，WindowServer 203，桌面已登录且解锁，无测试节点、插件或临时任务。[诊断清单](evidence/2026-12-14/depth/final/diagnostics.json)未见本次启动新增崩溃。没有更改第三方仓库、快照和旧开发虚拟机。

## 13:49 系统参数缓冲、三缓冲动画与索引实例化

- 最新可复用的构建是 `system-service-20261214-133301-666637`，提交 `f6b995f`，宿主 exe SHA-256 为 `8c9e2698830d79a6be1ae7d717e237a1295763af36b749fbb25fa78bdf37d8e1`。上一版 `system-service-20261214-125025-746284` 的宿主已不同。复现用 README 的主屏命令，实机验收时省略了 `--build` 从源码编译。新命令可以直接复用此轮产物。试验目录、失败记录和各程序判据见[归档](evidence/2026-12-14/argument-buffers/README.md)。
- `ecb23bb` 通过 RGFXM4 的操作 10 传递 Reims 函数布局查询。客体实现 RgfxRegionHolder，复用原有 RgfxFunction 和 RgfxArgumentEncoder。Windows 据库、函数、槽位和只读资源声明检查引用，向 Reims 查询本设备的实际缓冲地址，仅替换明确声明的指针字，完成后还原。当前限于顶点函数的扁平托管缓冲引用。03 的六个常规缓冲和三张图层需要九条记录，因此改为八个常规槽和四个独立大图层槽。04 实测每帧六个 16 位索引及 32 个实例。补充了设备丢失后停止等待托管写入，以及超过两条队列的真实配额回归。
- [联合主屏](evidence/2026-12-14/argument-buffers/primary/stopped.json)注册表编号 4294968514。原版 01、02、03、04 分别绘制 100、97、129、171 次。02 与 01 的全幅回读一致，03 三次 VIX 样本匹配第 47、66、88 步，04 匹配第 65、87、106 步，临时服务的十个客户端均回收。离线用 `scripts/test_metal_arguments.py` 的 unittest 发现模式和 `scripts/verify_metalcpp_triangle.py evidence/2026-12-14/argument-buffers/primary --sample 03-animation`。未宣称覆盖任意第三方应用。后续较明确的普通应用缺口是深度纹理、深度状态及带深度附件的渲染，原版 05-perspective 使用 Depth16Unorm。
- [真实 WindowServer](evidence/2026-12-14/argument-buffers/primary/summary.json)的五次颜色事务为恒等直通，类型 5 打开及其 GPU 队列为零。[平台拒载](evidence/2026-12-14/argument-buffers/primary/boot/display-service.txt)和[软件合成](evidence/2026-12-14/argument-buffers/primary/boot/composition.json)尚未解决。系统级目标继续保持未完成，仍须保留平台验证，查证正式加载接口和实际合成提交。
- [大图层回归](evidence/2026-12-14/argument-buffers/drawable/passed.json)24 幅画面、16,329,438 像素通过，1080p op4 和 op9 的回读中位数分别为 81.4355、44.0115 毫秒。[队列复测](evidence/2026-12-14/argument-buffers/recheck/stopped.json)同样通过。首次 VS 重建在 IDE 启动期间[挂起](evidence/2026-12-14/argument-buffers/final/stall.json)，确认身份后仅结束本次构建子进程，根因未确定。随后在 `9af6b83` 用 `verify.ps1 -Loops 100 -CheckRunningTahoe -CheckDisplay` [重建通过](evidence/2026-12-14/argument-buffers/final/build.json)，另有 [96 项 Python 测试](evidence/2026-12-14/argument-buffers/final/python.txt)。
- [结束状态](evidence/2026-12-14/argument-buffers/final/guest.json)启动会话 3B5D9A47-DA77-415A-904F-771D42EA04AC，VMX PID 7612，WindowServer PID 203。四个驱动就绪，目录驱动仍为 1.13.2。桌面已解锁，临时任务、发布节点、测试插件及客户端均已移除。[诊断报告](evidence/2026-12-14/argument-buffers/final/diagnostics.json)没有本次启动以来的新增崩溃。未修改第三方仓库、kext 和快照。

## 13:05 系统图形会话隔离、启动时序和主屏应用

- [本轮记录与试验目录](evidence/2026-12-14/queue-isolation/README.md)。当前可复用的服务构建为 `system-service-20261214-125025-746284`，客体和宿主功能提交 `5b17926`。重建后 guest-host.exe 的 SHA-256 仍为 `bc7ddcf65a2b7e734e09795989150da4a11b24704e411679ddf2aefa18f24b77`，包内两个文件和 GPU 提供程序也逐一匹配。开机控制程序独立编译，使用 `c1b64f4` 的两阶段激活。旧的 `system-service-20261214-120304-591315` 不能和当前宿主混用。未修改 kext。
- `daf1a52` 引入 RGFXM3。每个应用的设备处理失败后先释放该设备，再通知客体关闭对应的连接。故障后的命令收到 MTLCommandBufferStatusError，没有写入新的图像。共享链路、初始化或握手失败仍会影响服务。当前没有同一进程内重建失败设备的功能。测试中的直线图元和同一拷贝编码器连续两次填充仍不支持。前者触发 Windows 拒绝，后者在 Mac 端识别，两个进程均正常接到错误回调。请勿把所有应用兼容性问题都归为已解决。
- `a9cc0ff` 支持从非零顶点开始绘制三角形及条带。两个进程各用两条队列进行图层生产和合成，每轮 809,935 个 VIX 像素与原单三角形模式逐帧一致。[在线](evidence/2026-12-14/queue-isolation/online/verified.json)及[主屏](evidence/2026-12-14/queue-isolation/primary/verified.json)证据来自该版宿主、插件和提供程序，不能当作后续版本的独立验收。
- 首轮[启动超时及提前激活](evidence/2026-12-14/queue-isolation/early-activation/README.md)已保留。原来首次调用 renew 就会触发插件发布。现在 live 仅用于保活，等后端上线再通过 ready 明确激活。主屏合成、系统服务两次记录中首次保活与激活相隔 24.064、15.778 秒，全程保留各自的节点编号。延后发布时等候桌面上限 420 秒。中断后先查是否已有 removed.json。仍未激活的合成测试节点可以通过 `--boot-publication surface-mix-目录名/boot` 续接，清理入口 `tahoe_boot_display.py --collect` 也接受该目录。
- 最新一次用 `scripts/tahoe_system_service.py --primary --surface-client --verify-hotplug --verify-queues --verify-isolation --verify-primitive --slots 2 --seconds 30 --build system-service-20261214-125025-746284` 加测试机参数启动。[同一次主屏会话](evidence/2026-12-14/queue-isolation/desktop/stopped.json)中使用注册表编号 4294968525，七个客户端分别作提前订阅、双队列、保留会话、宿主拒绝、客体拒绝、复用槽位及 Apple 绘制。槽位编号 2、6、10 对应同一段内存的三次使用，原客户端在故障后仍有 36 次提交。空命令与空拷贝编码器都通过了宿主回执检查。[原版 01-primitive](evidence/2026-12-14/queue-isolation/desktop/verification.json)在前述故障后由 PID 1285 运行，共绘制 106 帧。实际 VIX 采样一幅，中央 222,784 个像素通过既有背景和三角形判据。首次启用开关时漏传选项的[无窗口记录](evidence/2026-12-14/queue-isolation/no-window/stopped.json)没有计为通过。
- [WindowServer](evidence/2026-12-14/queue-isolation/desktop/summary.json)仍没有类型 5 连接或 GPU 渲染队列。[系统启动日志](evidence/2026-12-14/queue-isolation/desktop/boot/composition.json)是软件合成，[加载记录](evidence/2026-12-14/queue-isolation/desktop/boot/display-service.txt)仍见平台库验证拒载。上游 Reims 开发环境有额外的系统信任前提，本项目没有采用其改变平台信任判定的做法。系统级目标仍未完成。继续关注能由平台正式加载的驱动路径以及普通应用的图元、编码器与设备恢复兼容性。
- `98dc5e5` 的[最终构建](evidence/2026-12-14/queue-isolation/final/build.json)使用 devenv.com 及 `verify.ps1 -Loops 100 -CheckRunningTahoe -CheckDisplay`，包含[五项隔离回归](evidence/2026-12-14/queue-isolation/final/isolation.txt)。另运行 [Python 全部 91 项](evidence/2026-12-14/queue-isolation/final/python.txt)。[独立复查](evidence/2026-12-14/queue-isolation/final/guest.json)确认启动会话 B8E10393-E1E6-40BC-A263-6B3DC9570FFD、VMX PID 7612、WindowServer PID 203、四个驱动、解锁桌面及完整清理。[诊断清单](evidence/2026-12-14/queue-isolation/final/diagnostics.json)没有新增崩溃。时间和编号都是本轮观测值，再次操作前需重新读取。

- 完成重建后另用 `5b17926` 的客体服务构建进行[在线条带复测](evidence/2026-12-14/queue-isolation/rebuilt/verified.json)，本机目录 `artifacts/surface-mix-20261214-130542-035245`。五幅 VIX 的 RGB 和回读 BGRA 摘要与此前条带版本逐帧一致。该次只走在线默认设备。[测试机结束状态](evidence/2026-12-14/queue-isolation/rebuilt/after.json)仍与上面的独立复查相同。

## 12:19 同一设备双队列、主屏合成应用与动态显示

- `f67febc` 把两条队列接入同一系统设备。客体通过 JKDUAL 查询服务支持，复用 Reims 的命令对象、线程安全提交环、完成分发器和资源空间，Windows 为第二个队列编号分配单独的提交与完成环，各有八个栅栏。仍只在同一进程的传输通道内串行执行。应用线程并发发出请求和实际 GPU 同时执行是不同的判据。兼容性边界包括每个设备会话最多创建两条队列、普通缓冲容量及编码器支持范围。没有改第三方仓库。
- [初次双队列验收](evidence/2026-12-14/device-queues/stopped.json)使用 `--pci --verify-queues --seconds 38`，只保证默认设备。单独应用通过系统 API 取得设备，先建资源后建队列，两个线程共 516 次回调。另将上游 `guest/bundle/tools/cb_probe.m` 的唯一设备类名过滤从 RgfxMetalDevice 改成 JKIOGPUDevice，保留其逐字节检查，[双队列交替 1,024 次和单队列 128 次](evidence/2026-12-14/device-queues/comparison.json)通过。实机目录 `artifacts/system-service-20261214-115242-446522`。
- [第一次主屏合成](evidence/2026-12-14/primary-queues/verified.json)在 `artifacts/surface-mix-20261214-115420-069051`。默认设备生产者和主屏消费者持有同一个注册表编号 4294968499，两个进程各开两条队列，各完成 5 次绘制。使用 `tahoe_surface_mix.py --primary --dual-queues --build <系统服务构建>` 走一次性开机节点、延后匹配、双进程合成和 VIX 校验。该命令会重启，需使用已核验、与当前宿主二进制匹配的 PCI 服务构建。
- [延后提交失败](evidence/2026-12-14/device-queues/delayed-failure/README.md)表明第一条队列保留命令时，第二条队列推进超过旧编号窗口会导致宿主退出。`9c23176` 改为在双队列上按总配额保留尚未提交的编号。用[失败时相同的客户端源码](evidence/2026-12-14/device-queues/delayed/queues.txt)在主屏实测 258 和 354 次提交、612 次回调、2,506,752 字节回读，另一进程在收到系统通知后完成三次复制。[停服记录](evidence/2026-12-14/device-queues/delayed/stopped.json)包含同一设备及 Windows 队列回执。最新可复用的构建是 `system-service-20261214-120304-591315`，使用 `--primary --surface-client --verify-hotplug --verify-queues --seconds 30` 生成，宿主 exe 的 SHA-256 为 `fecffb28efeaacaf946d622292df7e428883743c205d2053f1f3484242ad5bd2`。此前 `f67febc` 的宿主二进制不同。使用新版本完成[在线 PCI 双进程四队列复测](evidence/2026-12-14/device-queues/recheck/verified.json)，五次 VIX 核验通过，在线复测使用默认入口。
- [原版动态窗口实测](evidence/2026-12-14/device-queues/present/README.md)保留重叠、附近窗口阴影影响和移远后六次逐像素对照。六次 616×456 采样各与对应进程的完整 BGRA 纯色回读匹配。原版应用的 145 次零时间戳问题仍未解决，不能据此报告刷新率。测试后恢复系统设置窗口。离线运行 `scripts/verify_present_samples.py evidence/2026-12-14/device-queues/present/clear` 和 `-m unittest discover -s scripts -p test_device_queues.py`。
- [真实 WindowServer](evidence/2026-12-14/device-queues/delayed/boot/composition.json)仍启用软件合成，仍有[平台库验证拒载](evidence/2026-12-14/device-queues/delayed/boot/display-service.txt)，没有归属于它的 Metal 队列。上述主屏画面来自普通应用，保留系统设置和平台验证。另需处理其他尚未支持的命令使整个后端结束的可能性。当前修正只覆盖实际复现的延后提交。
- [最终实机状态](evidence/2026-12-14/device-queues/present/clear/after.json)为启动会话 FE6E9170-5023-4791-B07E-01D2EEC5868D、VMX 7612 和 JKVgpuCatalog 1.13.2，驱动未变。没有遗留测试插件、发布节点或服务，[诊断清单](evidence/2026-12-14/device-queues/present/clear/diagnostics.json)无本次启动以来的崩溃报告。`c90eb3b` 的[干净工作树检查](evidence/2026-12-14/device-queues/final/build.json)使用 devenv.com 及 `verify.ps1 -Loops 100 -CheckRunningTahoe`，另有 [Python 86 项](evidence/2026-12-14/device-queues/final/python.txt)。

## 目录驱动现在由发布脚本完成系统批准

- [脚本用法](scripts/tahoe_cua.md)和[自动批准](scripts/tahoe_approval.py)已接入 `tahoe_driver.py --driver catalog deploy`。命令需要 `--user` 及 `--host-key`，首次终端认证后不再逐个点控件。默认等待 600 秒。无需单独运行 MCP。新版本仍须在客体编译、核对源文件及产物清单、保留上一版 build-版本.json。已知旧目录版本由 `tahoe_driver.py` 检查。
- [1.13.1 实机记录](evidence/2026-12-14/cua-release/README.md)保留了首次卸载被拒绝、SSH 先于登录恢复和无标题过渡窗口导致的中断。两次 resume 续接原批准请求。现在只在完整匹配 kmutil 71、旧构建一致且服务空闲时执行一次准备重启。等待控制台和 CUA 初始化，在同一系统设置进程的唯一授权表单上操作。命令中断时先查 progress.json、当前启动及磁盘状态，用 resume 续接。已发出的凭据和重启不会自动重发。保留 `--manual-approval` 和 `--wait 0` 用于定位问题。
- `866045d` 在 Tahoe 26.7.3 / CUA 0.73.7 上从 1.13.1 升级到 1.13.2，[一次 deploy](evidence/2026-12-14/cua-deploy/deploy.json) 完成两次重启。启动会话依次为 CA06A274、9176653D 和 4F74A6CA。驱动 UUID `CFA09A56-4A12-3964-B4D1-D52FA6FF9108`，磁盘文件、AuxKC、已加载的内核和 [四个驱动的独立复查](evidence/2026-12-14/cua-deploy/loaded.json)均通过。发布目录 `artifacts/tahoe-driver/20261214-112825-561833`。自动化记录和回放用 `scripts/test_tahoe_approval.py`。没有修改其他虚拟机、合并快照或保存登录输入。
- [1.12.0](evidence/2026-12-14/display-gamma/results.json) 收到 5 次颜色请求，VMwareFramebuffer 返回 0xe00002c7。1.13.0 [七路会话](evidence/2026-12-14/display-passthrough/stopped.json) 实测四路上游提交 6,151 次，Apple 原版 [134 帧与 VIX 核验](evidence/2026-12-14/display-passthrough/verification.json) 通过，Reims 原版动态窗口 [49 次 presentedTime 均为零](evidence/2026-12-14/display-passthrough/present-output.txt)，不能根据程序退出码推断显示成功。1.13.0 的六次颜色请求仍失败。[1.13.1 统计](evidence/2026-12-14/color-error/results.json)定位到每张 1,024 项 RGB 源表有 6 个通道值在量化为 16 位时相差一个单位。1.13.2 用整数直接比较原始 binary32 值，按满幅绝对误差 2^-23、通道相同、端点准确和 256 项输出完全一致判定直通，保留原始误差统计。
- [1.13.2 主屏复测](evidence/2026-12-14/color-linear/results.json)来自 `artifacts/system-service-20261214-113306-620244`，使用 `--primary --surface-client --verify-hotplug --seconds 24 --build system-service-20261214-110552-154255`。主屏和默认设备均为 4294968496。进程 927 收到通知，Windows 端确认三次提交和 49,152 字节回读。WindowServer 203 绑定三次，五次事务均为恒等表，五次直通成功，硬件写表计数为零。[停服后主屏](evidence/2026-12-14/color-linear/screen-gamma.json)读回三通道各 256 项，最大误差为零。用 `scripts/verify_deferred_metal.py` 和 `scripts/verify_display_transactions.py` 各自传入 `evidence/2026-12-14/color-linear` 离线复核。
- [系统组合日志](evidence/2026-12-14/color-linear/boot/composition.json)仍明确记录软件合成，[加载记录](evidence/2026-12-14/color-linear/boot/display-service.txt)仍有 WindowServer 拒载非平台插件。该进程没有打开 Metal 连接，没有可归属的渲染队列。系统批准 kext 的流程自动化只覆盖内核扩展。继续系统集成须解决平台进程正式支持的驱动加载和渲染提交路径，保持系统验证设置，不能把恒等表、CPU 刷新或其他应用的 GPU 计数记到桌面合成。
- [本次运行结束](evidence/2026-12-14/color-linear/after.json)启动会话 A143C661-748B-44C8-8593-071442F569A0，无遗留发布、客户端、系统任务和临时插件。[诊断清单](evidence/2026-12-14/color-linear/diagnostics.json)没有本次启动以来的系统或用户崩溃报告。VMX PID 7612，磁盘链尾号 000021，本轮没有新增或合并快照。F 盘空间波动，曾低于 1 GiB，对 `target/debug`、`target/reims/debug` 和 `target/guest/debug` 启用了 NTFS 压缩。检查结束时 F 盘约 6.60 GiB 可用，重新操作前复查现场。
- 干净源码 `5e722be` 通过 [Windows 和运行态检查](evidence/2026-12-14/cua-deploy/final/build.json)，命令为 `scripts/verify.ps1 -Loops 100 -CheckRunningTahoe`，VS 项目用 devenv.com 重建。[批准相关 10 项](evidence/2026-12-14/cua-deploy/final/approval.txt)已接入检查，另有 [Python 全部 79 项](evidence/2026-12-14/cua-deploy/final/python.txt)。

## 10:33 延后发布的两次主屏启动已核验

- 先前通过离线能力让应用提前枚举的方案触发了 [6 份 RenderBox 崩溃报告](evidence/2026-12-14/early-discovery-failure/README.md)，已在 `38b6a6b` 撤下。沿用真实后端就绪后的发布和匹配，保留系统加载检查。
- JKVgpuCatalog 1.11.0 的[部署记录](evidence/2026-12-14/deferred/driver/deploy.json)来自正常的客体系统批准流程。第 20 个冷快照在更新前。1.11.0 之后可追加 `--defer-metal rematch-metal`，从 `8ff2d2d` 起 `--primary --surface-client` 默认选择这一模式，预安装对照除外。仅管理连接可激活，保持原有显示节点编号。两种在线模式均经过同一进程从零设备到 GPU 复制的验证。
- [首次图像采样](evidence/2026-12-14/deferred-first/README.md)发生在窗口出现动画期间，已保留失败证据。第二轮使用默认入口与 `--verify-hotplug --seconds 78`，窗口稳定后通过客体 CUA 将原版窗口放在距 Dock 较远的位置，VIX 像素核验成功。服务构建位于 `artifacts/system-service-20261214-102007-707754`。[结果](evidence/2026-12-14/deferred/results.json)覆盖订阅、复制、主屏、四进程并发和原版窗口。暂停前的启动会话已确认[正常清理](evidence/2026-12-14/deferred/after.json)，同一启动没有新增崩溃报告。用 `scripts/test_deferred_metal.py` 和 `scripts/verify_deferred_metal.py evidence/2026-12-14/deferred` 离线复核。
- [WindowServer](evidence/2026-12-14/deferred/boot/study.json) 对直接显示内存的写锁、解锁和刷新各 662 次。新增通知并未解决[平台进程拒载](evidence/2026-12-14/deferred/boot/display-service.txt)。它没有 Metal 连接和 GPU 队列，五笔未能处理的显示事务均有前置颜色请求，仍需分开查证。

## 09:43 的交接入口

最终源码检查基于干净提交 `26b5849`。[Windows 检查](evidence/2026-12-14/preinstall/final/build.json)使用 `scripts/verify.ps1 -Loops 100 -CheckRunningTahoe`，VS 部分由 devenv.com 重建。另运行全部 62 项 Python 单测，均通过。[最终版独立校准脚本](evidence/2026-12-14/preinstall/final/pages.json)读回 422 行，和之前的 421 行相差一次背景访问，两次独立校准均为 50 个进程各 8 条记录。[最终客体状态](evidence/2026-12-14/preinstall/final/guest.json)四个驱动均就绪，测试插件与临时系统任务已移除。工作树及第三方仓库均已检查，本地 CodeGraph 索引仅在各自仓库的 `.git/info/exclude` 中排除，未改第三方源码。

- 当前 JKVgpuCatalog 为 1.10.0，UUID `7EBD8AF9-5C9B-312E-8A02-068FDFD57464`，源码 `ed18704`。[第十九个冷快照](evidence/2026-12-14/preinstall/driver/snapshots.txt)位于 1.9.0 完成刷新之后。新驱动[部署记录](evidence/2026-12-14/preinstall/driver/deploy.json)和[停服后状态](evidence/2026-12-14/preinstall/after.json)已核对，启动会话 7FC2E986-E854-45AC-9352-0AC17F00884E，VMX PID 4772，磁盘尾号 000019。重新进入工作区需重新查现场。目录驱动、加速器、Metal 和桥接包都保留在专用测试机中，测试插件与临时 launchd 任务已经移除。
- 普通应用使用 `scripts/tahoe_system_service.py --primary --surface-client`，这会重启专用测试机。参数和登录方式见 README。当前复用的插件和提供程序来自 `system-service-20261214-091219-982103`，编译自 `5a3a9cf`，后续修改只涉及控制和内核路径。插件安装在桌面启动后。只验证普通默认设备可不传这两个参数。上个版本已验证主屏选择、系统报告、普通应用、独立队列、IOSurface 和 VIX，勿从旧交接恢复 15 文件 WIP。
- 为排除插件放置过晚，使用 `--primary --surface-client --preinstall --build system-service-20261214-091219-982103 --seconds 72` 对照，开机前后逐一核对同一插件签名文件。1.9.0 当时的 128 行表丢了 4 次访问，保留[首次未通过的记录](evidence/2026-12-14/preinstall-overflow/boot/boot.ndjson)。1.10.0 从同一时刻冻结最多 512 行，原 3,112 字节响应不变。四页独立校准 421 行均完整。复测的[系统记录](evidence/2026-12-14/preinstall/summary.json)有 6,626 次事件、126 行，0 丢失、0 在途。窗口服务完成了 782 次直接显示内存写入加锁、解锁与刷新。没有建立 GPU 渲染队列。四个独立应用合计提交 7,486 次，原版 Apple 示例绘制 105 帧。
- [WindowServer 启动日志](evidence/2026-12-14/preinstall/boot/display-service.txt)中本次有 56 条平台库验证拒绝记录。该数字为日志行数，不能等同于独立进程、设备或帧数。macOS 的平台进程拒绝映射临时 ad hoc 插件。内核扩展获准不会使该插件成为平台二进制。普通 Developer ID 不提供这项证明。继续工作需重点查证可被系统正式加载的用户态驱动集成方式。另有沙盒进程不能访问本地套接字、早于服务就绪的客户端没有重新枚举、显示事务仍无法处理颜色请求及提交新 IOSurface 等问题。保持现有系统验证与权限设置。没有 Windows 主机上归属于真实 WindowServer 的绘图提交、回执和屏幕证据，不能判定目标完成。
- 离线用 `scripts/verify_startup_gpu.py evidence/2026-12-14/preinstall`、`scripts/verify_ioaccel_surfaces.py evidence/2026-12-14/ioaccel-flush` 和 `scripts/test_primary_display.py`。如需重跑四页校准，用 `scripts/tahoe_catalog_pages.py` 传测试账号和 SSH 主机指纹。开机前安装模式只用于定位，异常中断先检查 `artifacts/system-service-*/boot/armed.json`。恢复收集需指定该 boot 目录，校验签名文件摘要与归属之后才可清理。运行中 F 盘可用空间约 9.6 GB，已有快照链不要删除或合并。

## 09:18 的显示内存与刷新结果

- 第 17、18 个冷快照分别在升级 1.8.0 和 1.9.0 前。当前 JKVgpuCatalog 1.9.0，UUID `977377D0-3B36-3F76-ACDB-26F81FD0D515`，部署通过[正常批准与重启](evidence/2026-12-14/ioaccel-flush/driver/deploy.json)。两版都通过 CUA 的系统审批流程，1.7.0 首次热重启的停滞没有再出现。
- `294586e` 通过 [732 次成对写锁](evidence/2026-12-14/ioaccel-reference/surfaces.json)，`5a3a9cf` 通过 [777 次写锁、解锁和刷新](evidence/2026-12-14/ioaccel-flush/surfaces.json)。只允许已经绑定的任务借用已存在的 framebuffer 映射，不给新任务创建映射。另有 19 次调用时无有效管线，返回不允许。未增加 GPU 提交。查 `scripts/test_ioaccel_surfaces.py`。实机服务用 `scripts/tahoe_system_service.py --primary --surface-client`，可从源码编译或用 `--build system-service-20261214-091219-982103`。显卡报告、窗口及主屏查询有效；WindowServer 仍无类型 5 及 Metal 工作队列，5 笔带未支持颜色请求的事务没有送新 IOSurface。新启动进程的主屏设备正常，早于插件启动的观察者仍不枚举设备。

## 08:56 的显示表面结果

- `017d653` 的 JKVgpuCatalog 1.7.0 保留旧模式，`8c373e6` 新增独立开关 `--primary --surface-client`，包含管线绑定和调用进程自带内存的类型 0 表面。更新后的首次热重启发生[启动停滞](evidence/2026-12-14/ioaccel-surface/driver/stall.json)。当时类型 0 未启用，VMware 工具无心跳，控制台苹果标志约一半。软关机失败，专用机断电后创建第 16 个冷快照。第 15 个是安装前的正常关机快照。同一磁盘和引导配置冷启动恢复，[加载核验](evidence/2026-12-14/ioaccel-surface/driver/resume.json)通过，没有找到 panic 文件。原始 VMX 日志和控制台画面在本地 `artifacts/surface-open-cold/`，无证据证明这次停滞由哪个组件引起。
- [独立校准](evidence/2026-12-14/ioaccel-surface/caller/verified.json)通过，明确只覆盖调用者自身缓冲。后续热重启成功，[真实 WindowServer](evidence/2026-12-14/ioaccel-surface/boot/study.json)打开 12 个表面，12 次设置标识，16 次有缓冲区的区域登记成功。6 次撤销缓冲和 1,610 次无缓冲区的区域更新返回不支持。仍无 GPU 队列。[前台运行](evidence/2026-12-14/ioaccel-surface/stopped.json)与[四个上游进程](evidence/2026-12-14/ioaccel-surface/sessions.json)、[原版应用](evidence/2026-12-14/ioaccel-surface/verification.json)通过。启动会话 FCFA92C4-213C-45CF-A0D7-E48D5CD05F06，VMX PID 49868，构建目录 `system-service-20261214-084241-182726`。

## 05:21 的显示事务结果

- `7b5a899` 通过客体 CUA 授权更新为 1.6.0，UUID 17931261-D8E3-3A8D-8290-047957E70712。[第十四个冷快照](evidence/2026-12-14/display-transactions/driver/snapshots.txt)保存 1.5.0。控制器在客体编译两个 Reims 原版头文件及 [264、280 字节事务检查](evidence/2026-12-14/display-transactions/driver/pipe-check.txt)，536 处非零字段均未误判为空操作。
- [实测](evidence/2026-12-14/display-transactions/analysis.json)来自 `--primary --display-pipe --seconds 52`。主屏、默认和两个端口查询指向 4294968497。WindowServer 203 打开、关联各两次，开始五次，提交五次。kind 5 记录长度和内容类别，kind 6 记录变化掩码的低位与高位。全部五笔 kind 5 值均为 256，表示先前的颜色请求不受支持，提交结构除编号外全零。没有 IOSurface、通知和实际画面提交。没有把拒绝记为已完成。四路上游提交 8,771 次，Apple 原版绘制 104 帧。可用 `scripts/verify_display_transactions.py evidence/2026-12-14/display-transactions` 离线复核。
- 此时启动会话 259BAD52-033C-44AA-8A56-7BB3A5EA7137、VMX PID 4968，见[撤销与驱动状态](evidence/2026-12-14/display-transactions/after.json)。服务构建目录 `system-service-20261214-051614-634679`。后续需调查类型 0 的 12 次请求及显示表面的真实来源，不能把 VMwareFramebuffer 的显存直接当作项目所有，不能跳过 WindowServer 自身的加载和绘图队列证明。

## 05:10 的真实 WindowServer 绑定结果

- [第 13 个冷快照](evidence/2026-12-14/display-association/driver/snapshots.txt)保存了主屏 1.4.0 环境。1.5.0 驱动由客体 CUA 批准并重启。重启打断一次 shasum（远端状态 -1），原部署记录保留，后续通过 [resume](evidence/2026-12-14/display-association/driver/resume.json) 核验 CE50A89C-C962-3912-9DD5-2B7F9CA108D4，脚本已修复重启中断处理。新的启动会话与四个驱动状态见[停服后](evidence/2026-12-14/display-association/after.json)。
- `a2dd9a6` 的 `scripts/tahoe_system_service.py --primary --display-pipe --seconds 55` 已实测。若仍用这套构建，本机目录为 `system-service-20261214-050533-470230`。选项会重启测试机。新增类型 4 的调用记录中 kind 3 是绑定前的选择器，kind 4 是绑定成功及之后的选择器，kind 1 才是打开类型。空回执不能计为呈现成功。离线执行 `scripts/test_display_association.py`。
- [普通程序](evidence/2026-12-14/display-association/unprivileged.json)能读取能力表，无法绑定主屏。真正的 [WindowServer 203](evidence/2026-12-14/display-association/boot/study.json) 两次打开并绑定成功，随后 4、7、8 各五次返回不支持。没有启动事务后的成功呈现、类型 5 或 Windows 渲染队列。类型 0 仍为不支持。主屏 API 和 [四路提交](evidence/2026-12-14/display-association/sessions.json)、[Apple 原版窗口](evidence/2026-12-14/display-association/verification.json)继续通过。

## 04:57 的主屏接入结果

- 目录驱动 1.4.0 经开发机上的正常 CUA 流程升级并重启。[第十二个冷快照](evidence/2026-12-14/pci-display/driver/snapshots.txt)在这次升级前。[重启记录](evidence/2026-12-14/pci-display/driver/deploy.json)和[操作经验](scripts/tahoe_cua.md)。显示 PCI 节点由唯一的 VMwareFramebuffer 向上定位，核对 VMwareGfx 及硬件编号，只挂接项目加速器。原有 IOResources 后端仍负责绘图端点。
- 主屏 GPU 分组的有效改变见 [GPUWrangler](evidence/2026-12-14/pci-display/display-service.txt)。[旧端口对照](evidence/2026-12-14/pci-display/service/route.json)显示重新发布不能沿用旧节点。必须保持同一启动节点。这个阶段不能通过在线切换分辨率解决。
- 实机从主屏取设备的应用使用了 [CGDirectDisplayCopyCurrentMetalDevice](https://developer.apple.com/documentation/metal/getting-the-gpu-that-drives-a-views-display)，二进制没有默认设备导入。与使用默认设备的 XPC 生产者分别打开两条 GPU 队列。两库、三条管线、十次提交和 809,935 个屏幕像素均已核验。见 [主屏结果](evidence/2026-12-14/primary/verified.json)和[启动时的访问](evidence/2026-12-14/primary/boot/study.json)。前台服务随后独立重启，重复核对主屏，运行四个原版上游进程与 Apple 原版 01-primitive。[启动和释放](evidence/2026-12-14/primary-service/stopped.json)与[退出后](evidence/2026-12-14/primary-service/after.json)。此时 VMX PID 23976，启动会话 33911CAE-1910-47DB-A00C-C7AA9B61BAF3，系统服务已退出。原版应用绘图不依赖项目启动器，但需要在插件就绪后启动。早于插件的观察进程一直看到空列表。
- 实用入口为 `scripts/tahoe_system_service.py --primary`，另传账号和主机指纹，**会重启 Tahoe**。上次成功为 `4af6de7`、`--seconds 65`，本机构建 `system-service-20261214-045142-507271`。主屏双进程验收使用 `scripts/tahoe_boot_display.py --arm-for-next-boot --pci --metal`，正常重启，SSH 和桌面就绪后尽快执行 `scripts/tahoe_surface_mix.py --multiple-pipelines --boot-publication 开机目录名 --build 已验证的服务构建目录名`，两步均另传身份参数。开机程序无续期时至多等待四分钟。只操作项目创建且摘要确认过的启动任务。中断后用 `scripts/tahoe_boot_display.py --collect 开机目录名` 取回记录并清理。离线执行 `scripts/test_primary_display.py` 和 `scripts/tahoe_surface_mix.py --verify evidence/2026-12-14/primary`。
- 在两轮成功的主屏启动中，WindowServer 均真实尝试类型 0 十二次、类型 4 两次，返回 0xe00002c7，无类型 5，无主机队列。启动时仅有插件属性，插件在 SSH 和桌面恢复后临时安装，故不能把在线发布时的库验证日志直接归因于这两轮。另见[同 PCI 在线发布的拒载记录](evidence/2026-12-14/pci-display/service/windowserver.json)。系统 XNU 扩展授权与 WindowServer 允许的插件来源条件仍相互独立。后续着重 Reims 的 RgfxSurfaceUserClient 和 RgfxDisplayPipeUserClient，必须按真实回执决定事务结果。禁止把应用合成、主屏 ID 或仅有驱动打开当作桌面合成通过。

## 04:32 的主屏分组诊断与多库绘制

- 设备实现 `dd1fa15` 支持先建资源、同设备多库多管线。首次实机完成后，核验脚本读取应用身份过早，`15e618c` 修正后[原始记录离线通过](evidence/2026-12-14/multi-library/first/offline.json)。[复测](evidence/2026-12-14/multi-library/verified.json)同时切换分辨率，五幅真实合成图完全符合预期。还通过[拒绝恢复](evidence/2026-12-14/multi-library/recovery/verified.json)、[四路实机](evidence/2026-12-14/multi-library/service/sessions.json)、[24 幅和计时](evidence/2026-12-14/multi-library/regression/drawable.json)。本轮本地构建为 `system-service-20261214-041601-667844`。内核或插件再变更后需重新构建。旧版本中的单库、单管线限制已更新，仍只有一个可领取的队列。
- [退出登录](evidence/2026-12-14/boot-display/logout.json)不会重建 WindowServer。独立校准的普通账号在控制台退出登录后类型 5 返回未授权。没有以此推断 WindowServer 的权限。一次性开机实验[第一轮](evidence/2026-12-14/boot-display/first/boot.ndjson)误将只挂接的 JKVgpuMetal 视作可匹配服务，未发布。已撤销任务，修正为通过已注册的目录服务执行。重启后，[第二轮](evidence/2026-12-14/boot-display/study.json)在 WindowServer 启动后 2.783 秒暂时只关联显示路径，持续 60 秒，内核记录显示 WindowServer 读到 IOAccelIndex，无类型 4 或 5 请求。客体 Tools 恢复后取得的[桌面样本](evidence/2026-12-14/boot-display/desktop.json)已在撤销之后。
- [WindowServer 日志](evidence/2026-12-14/boot-display/display-service.txt)与[实际 PCI 树](evidence/2026-12-14/boot-display/pci.json)显示 GPUWrangler 的两个分组。15ad:0405 有 framebuffer 0x100000475，accel 为零。无 PCI 的另一组有项目加速器 0x1000004c9，framebuffer 数量为零。后续用同 PCI 挂接做对照，保留旧发布路径，分别核验分组、管线打开、插件加载、主屏和 GPU 队列归属。

## 04:10 的多应用错误恢复

- `9421c41` 通过了[干净构建](evidence/2026-12-14/shader-recovery/build.json)。宿主和 Mac 插件已同步更新，旧构建不可混用。在这台机器复用 `--build system-service-20261214-040734-402700`，或省略从源码构建。此前编译错误见[生产者副本类型](evidence/2026-12-14/shader-recovery/initial-build-error.txt)。
- [系统服务](evidence/2026-12-14/shader-recovery/service/stopped.json)的四个[原版上游客户端](evidence/2026-12-14/shader-recovery/service/sessions.json)共提交 9,219 次。Apple 的 [01-primitive](evidence/2026-12-14/shader-recovery/service/verification.json)绘制 100 帧。5 个进程均在类型 5 记录中。WindowServer 仍被拒载。主屏无 GPU。
- [同版双进程测试](evidence/2026-12-14/shader-recovery/verified.json)使用 `--retry-shaders`。应用拿到真实的两次 Metal 错误后，在原队列重试成功，另一队列仍正常合成。宿主记录的实际原因为库容器版本不支持和顶点函数阶段不符。库失败不占资源，管线失败只保留待销毁编号。设备回复异常、传输损坏及其他未覆盖的失败仍可能停服。

## 03:48 至 04:02 的显示管线进展

- `80f5e0d` 更新 JKVgpuCatalog 至 1.3.0。在管理员持有的临时连接上统计项目设备的打开请求和六类属性读取。记录调用进程、种类、结果、次数、首次序号、丢失和在途总数。只记录本项目发布的节点。沿用原有发布与撤销权限，不提供类型 4 的虚构功能。
- 第十一个[冷快照](evidence/2026-12-14/display-pipe/driver/snapshots.txt)位于升级前。实机通过[客体 CUA 的正常授权](scripts/tahoe_cua.md)，[启动后四个驱动](evidence/2026-12-14/display-pipe/driver/loaded.json)核验一致。[最新停服记录](evidence/2026-12-14/display-pipe/driver/post-display.json)的启动会话为 `C7E45132-4AA3-4467-9076-8525547C7AC1`，VMX PID 28356。以下旧版号仅适用于各自历史记录。
- [只发布显示路径](evidence/2026-12-14/display-pipe/without-plugin.json)及 `50cb141` 的[双 GPU 联合试验](evidence/2026-12-14/display-pipe/verified.json)均未发现系统主动打开类型 4。联合试验按 2063×1334、2048×1280、2063×1334 切换和恢复。合成后有 106 次记录。WindowServer 203 读取两个插件属性成功，随后系统明确拒绝加载 JKIOGPU。1358 与 1359 成功打开类型 5 并实际执行五帧，1366 在最后独立尝试类型 4 和 5，分别返回不支持和成功。总数 114，丢失与在途均为 0。限制在本轮观察时段内。未覆盖绕过单属性读取的批量查询，也不能据此判断插件加载成功后是否需要类型 4。
- 复测可在下方双进程命令追加 `--probe-display`。若复用先前构建，插件和提供程序沿用经哈希核验的版本，控制程序、显示诊断和应用在客体重新编译。下一次判断重点是能否让系统接受图形驱动、主屏返回真实设备，以及真实 WindowServer 提交合成。不要用独立校准程序的打开请求推断系统需要显示管线。

## 此前的双进程合成进展

- 当前功能提交 `d2b1306`。前台服务默认使用系统域 launchd 的临时套接字，服务实际 UID 501、父进程 PID 1。控制套接字面向桌面账号，绘图套接字也允许图形系统账号。ACL 授权不代表真正的 WindowServer 已接入。退出后核对 `launchctl print system/local.jk.JKVgpuService` 找不到任务，且 `/Library/Application Support/local.jk.JKVgpuService` 不存在。不要覆盖未知同名文件。新版本可使用 `--transport private` 回归私人端点。
- 当前启动会话 `B82D2B7C-8E67-44A2-B0EE-092D83989619`，VMX PID 43320，见[启动前](evidence/2026-12-14/gpu-surfaces/before-shutdown.json)、[关机成功](evidence/2026-12-14/gpu-surfaces/cold-stop.txt)、[重启后](evidence/2026-12-14/gpu-surfaces/after-cold.json)。冷启动沿用第十个快照后的磁盘链，没有回滚。测试机在本轮结束时已停服。启动会话、PID 和设备编号会变，后续仍以现场为准。
- [XPC 双进程双队列](evidence/2026-12-14/gpu-surfaces/verified.json)已在正式系统入口实现。生产者通过系统 Metal 直接绘制共享 IOSurface，合成进程通过 XPC 取得相同表面并在另一条 GPU 队列混合。写入端完成事件在回读和解锁后才发布，读取端按修改序号更新。每个表面一次只承担输入或输出用途。两条队列在不同的 Reims 上下文，当前仍要跨 VM 回读及再上传。[冷启动复测](evidence/2026-12-14/gpu-surfaces/cold/verified.json)和[CPU 生产者对照](evidence/2026-12-14/gpu-surfaces/cpu/verified.json)各 5 幅真实桌面画面与双 GPU 路径完全匹配。
- 在这台机器可执行 `& $py -X utf8 -u scripts/tahoe_surface_mix.py --user $cfg.user --host-key $cfg.host_key --build system-service-20261214-033410-858376`。可追加 `--cpu-producer`。离线使用 `& $py -X utf8 scripts/test_surface_mix.py`。全量入口和合成验收互斥。
- [在线切换和恢复显示模式](evidence/2026-12-14/launchd/modes/linked.json)未解决主屏关联。当前版本仍然是[默认设备有端口、显示系统无端口](evidence/2026-12-14/gpu-surfaces/service/route.json)，[冷启动后平台库验证仍拒绝](evidence/2026-12-14/gpu-surfaces/cold/windowserver.json)。不要将前台应用的 GPU 图层合成记为桌面加速。上游有独立的显示管线用户客户端 `reims-vgpu/guest/kext/src/RgfxDisplayPipeUserClient.hpp`，本项目的 `JKVgpuPublished` 目前只转交类型 5。后续应独立查明当前显示系统是否实际尝试打开显示管线、由哪个进程打开以及如何完成真实的显示事务。不要宣告不具备的能力，也不要假定实现显示管线能解决平台签名。

## 可用入口

只用 `F:\Virtual Machines\VMware-vGPU-Tahoe26\macos.vmx`，保留其他虚拟机。第十个[停服冷快照](evidence/2026-12-14/system-service/cold/cold.json)为 `Tahoe-26.7.3-System-Metal-Service-Cold-20261214`。当时两块活动盘尾号 000010，重开后启动会话 `0C6F2BC2-EFB6-4CF5-A0BA-B9C2AFE36B5C`。四个已加载驱动与磁盘、AuxKC 一致。JKVgpuCatalog 1.2.0 UUID `0DC9D540-6B2D-3311-BBE2-AB37D4A40F02`。新启动后重新查 PID、设备编号及 SSH 地址。客体 Tools、SSH、自动登录和 Mac 版 Cua Driver 0.73.7 可用。[客体 CUA 实测流程](scripts/tahoe_cua.md)已含 kext 专用允许操作。SSH 可早于桌面恢复。

```powershell
git status --short --branch
git log -6 --oneline
codegraph explore "WindowTransport JKPublicationClient draw_managed prepare serve"
$py = '.\artifacts\ssh-env\Scripts\python.exe'
$cfg = Get-Content -LiteralPath 'artifacts\cua-guest\connection.json' -Raw | ConvertFrom-Json
& $py -X utf8 scripts/tahoe_driver.py --user $cfg.user --host-key $cfg.host_key --driver catalog status
& $py -X utf8 -u scripts/tahoe_system_service.py --user $cfg.user --host-key $cfg.host_key
```

登录值只在交互提示输入。服务默认从源码构建。在当前机器可追加 `--build system-service-20261214-033410-858376` 复用通过正常退出和哈希核验的 d2b1306 产物。宿主程序变更时省略该参数重新编译。按 Q 撤销设备并等待活动队列排空，也可传 `--seconds 30` 定时关闭。只在专用机上使用，会改变所有进程的 Metal 枚举，有图形会话重启风险。控制进程收到周期续期才保持发布，不会写入开机流程。运行前后检查 `JKVgpuPublished`、`JKVgpuClient`、`/Library/GPUBundles/JKIOGPU.bundle` 和 WindowServer。正常结束会在 `artifacts/system-service-*` 记录 `stopped.json`。断电或强行结束可能留下临时插件，不要覆盖或误删未知文件。服务日志的 `host_binary_sha256` 为程序摘要，`host_sha256` 为宿主日志摘要。系统服务、目录测试、图层和 provider 测试独占相同窗口，顺序运行。VS 工程走 `scripts/verify.ps1` 使用的 devenv.com。

## 此前 219b49c 已验证的能力和边界

- [首轮干净的 op9 评估](evidence/2026-12-14/wide-op9/display.json)及[最终源码同图复测](evidence/2026-12-14/primitive/regression/drawable.json)均核对 24 幅真实桌面图、28 帧同图读回和中途断连排空。最终源码为 `219b49c`，另一份[同版兼容性回归](evidence/2026-12-14/primitive/regression/queues.json)覆盖两次串行、四路并发和第 4 路提前退出。再次遇到 GPU 摘要全对但 VIX 大窗口失败，先用客体 CUA 定位遮挡。曾有早期 01-primitive 崩溃提示遮挡两组大图，已保留失败数据，确认提示所属进程后点“忽略”并重跑。不要点击发送报告。
- [系统 API](evidence/2026-12-14/system-metal/passed.json)已可在发布期间枚举和返回默认设备。[前台服务](evidence/2026-12-14/system-service/stopped.json)支持普通进程和已有观察者，原版 Reims submit_probe 经默认设备提交。停服后恢复空设备列表。临时插件仅为 ad hoc 签名。没有更改系统库验证设置。
- Apple [LearnMetalCPP](https://developer.apple.com/metal/LearnMetalCPP.zip) 存在本地 `artifacts/LearnMetalCPP.zip` 和对应独立 Git 仓库 `LearnMetalCPP`。126 个原始文件已逐字节核对。客体用原版 Makefile 编译 `build/00-window`、`build/01-primitive`，只加最小 app 包结构和 Info.plist，从未修改示例源码。两者均通过默认 Metal 设备运行。00 的纯色窗口无顶点绘制。01 使用应用自带 MSL、托管顶点数据和实际管线，见 [VIX 图像](evidence/2026-12-14/primitive/frame.png)及[独立核对](evidence/2026-12-14/primitive/verification.json)。正式服务复测的[当前显示系统结果](evidence/2026-12-14/primitive/service/route.json)仍为零，且[最新 WindowServer 记录](evidence/2026-12-14/primitive/service/windowserver.json)明确拒载。若要离线复测，运行 `scripts/verify_metalcpp_triangle.py evidence/2026-12-14/primitive`。
- 新增的运行时路径用 `JKDRAW` 协商，库创建消息最多 16 KiB，允许单个简单的渲染管线和非索引三角形，托管顶点缓冲依靠 `didModifyRange:` 传输。尚有单设备仅一条队列、普通缓冲区 64 KiB、编译与管线布局、通用材质和计算等限制。不要把上游原版示例的通过当成任意应用兼容。不要通过伪造渲染结果或改动应用来匹配这些限制。

## 仍待解决

1. [联合实验](evidence/2026-12-14/metal-display/linked-clients.json)中，`IOAccelFindAccelerator` 和系统默认设备的 `acceleratorPort` 在同一进程内完全一致。SkyLight 的显示查询返回成功但给出空端口，两个独立进程的 `CGDirectDisplayCopyCurrentMetalDevice` 均为空。回读 CPU 数据、给 framebuffer 设置路径或单独发布插件都不能证明主屏的 Metal 关联。显示系统诊断仅用于 Tahoe x86_64，查看 `guest-metal/DisplayRoute.m`，不把它塞进客户端。联合验收 `scripts/tahoe_system_metal.py --link-display --temporary-system-trial` 还需传账号和主机指纹，主屏失败时保留 `linked-clients.json` 而不生成 `passed.json`。
2. [WindowServer 仍被拒载](evidence/2026-12-14/system-service/cold/windowserver.json)。观察到的平台签名条件与 kext 批准独立。当前用户没有有效本地签名身份，普通 Developer ID 不构成平台签名证明。下一步应优先查证能被系统接受的设备驱动及显示集成方式，不要反复用同一份 ad hoc 插件尝试全局发布来证明合成。即使解决加载问题，还需看到 WindowServer 本身创建的队列、真实图层合成提交和回读、主屏关联及冷启动结果。
3. [客体现有驱动清单](evidence/2026-12-14/system-service/cold/builtin.json)中 AppleParavirtGPUControl 匹配 `106b:eeee`，Workstation 实际提供 `15ad:0405`，两者没有匹配。Apple 的 [Paravirtualized Graphics](https://developer.apple.com/documentation/paravirtualizedgraphics/) 方案需要虚拟化宿主也提供对应的服务。装有 Apple 的用户态 bundle 不等于存在适用的虚拟硬件或 Windows 后端。后续评价替代路线仍需保留 Windows Workstation 与 Reims 的目标。
