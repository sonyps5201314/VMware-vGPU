# VMware-vGPU 续接 · 2026-12-14 系统 Metal 服务

原交接的 15 个文件已核对并继承，大图层与 op9 已完成。不再恢复旧补丁。用户最终目标仍然有效。下一轮先核对 Git、测试机启动会话和实际安装状态，再从系统显示端口及 WindowServer 的加载条件继续。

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

登录值只在交互提示输入。服务默认从源码构建。在当前机器可追加 `--build system-service-20261214-024449-908404` 复用通过正常退出和哈希核验的 219b49c 产物。宿主程序变更时省略该参数重新编译。按 Q 撤销设备并等待活动队列排空，也可传 `--seconds 30` 定时关闭。只在专用机上使用，会改变所有进程的 Metal 枚举，有图形会话重启风险。控制进程收到周期续期才保持发布，不会写入开机流程。运行前后检查 `JKVgpuPublished`、`JKVgpuClient`、`/Library/GPUBundles/JKIOGPU.bundle` 和 WindowServer。正常结束会在 `artifacts/system-service-*` 记录 `stopped.json`。断电或强行结束可能留下临时插件，不要覆盖或误删未知文件。服务日志的 `host_binary_sha256` 为程序摘要，`host_sha256` 为宿主日志摘要。系统服务、目录测试、图层和 provider 测试独占相同窗口，顺序运行。VS 工程走 `scripts/verify.ps1` 使用的 devenv.com。

## 已验证的能力和边界

- [首轮干净的 op9 评估](evidence/2026-12-14/wide-op9/display.json)及[最终源码同图复测](evidence/2026-12-14/primitive/regression/drawable.json)均核对 24 幅真实桌面图、28 帧同图读回和中途断连排空。最终源码为 `219b49c`，另一份[同版兼容性回归](evidence/2026-12-14/primitive/regression/queues.json)覆盖两次串行、四路并发和第 4 路提前退出。再次遇到 GPU 摘要全对但 VIX 大窗口失败，先用客体 CUA 定位遮挡。曾有早期 01-primitive 崩溃提示遮挡两组大图，已保留失败数据，确认提示所属进程后点“忽略”并重跑。不要点击发送报告。
- [系统 API](evidence/2026-12-14/system-metal/passed.json)已可在发布期间枚举和返回默认设备。[前台服务](evidence/2026-12-14/system-service/stopped.json)支持普通进程和已有观察者，原版 Reims submit_probe 经默认设备提交。停服后恢复空设备列表。临时插件仅为 ad hoc 签名。没有更改系统库验证设置。
- Apple [LearnMetalCPP](https://developer.apple.com/metal/LearnMetalCPP.zip) 存在本地 `artifacts/LearnMetalCPP.zip` 和对应独立 Git 仓库 `LearnMetalCPP`。126 个原始文件已逐字节核对。客体用原版 Makefile 编译 `build/00-window`、`build/01-primitive`，只加最小 app 包结构和 Info.plist，从未修改示例源码。两者均通过默认 Metal 设备运行。00 的纯色窗口无顶点绘制。01 使用应用自带 MSL、托管顶点数据和实际管线，见 [VIX 图像](evidence/2026-12-14/primitive/frame.png)及[独立核对](evidence/2026-12-14/primitive/verification.json)。正式服务复测的[当前显示系统结果](evidence/2026-12-14/primitive/service/route.json)仍为零，且[最新 WindowServer 记录](evidence/2026-12-14/primitive/service/windowserver.json)明确拒载。若要离线复测，运行 `scripts/verify_metalcpp_triangle.py evidence/2026-12-14/primitive`。
- 新增的运行时路径用 `JKDRAW` 协商，库创建消息最多 16 KiB，允许单个简单的渲染管线和非索引三角形，托管顶点缓冲依靠 `didModifyRange:` 传输。尚有单设备仅一条队列、普通缓冲区 64 KiB、编译与管线布局、通用材质和计算等限制。不要把上游原版示例的通过当成任意应用兼容。不要通过伪造渲染结果或改动应用来匹配这些限制。

## 仍待解决

1. [联合实验](evidence/2026-12-14/metal-display/linked-clients.json)中，`IOAccelFindAccelerator` 和系统默认设备的 `acceleratorPort` 在同一进程内完全一致。SkyLight 的显示查询返回成功但给出空端口，两个独立进程的 `CGDirectDisplayCopyCurrentMetalDevice` 均为空。回读 CPU 数据、给 framebuffer 设置路径或单独发布插件都不能证明主屏的 Metal 关联。显示系统诊断仅用于 Tahoe x86_64，查看 `guest-metal/DisplayRoute.m`，不把它塞进客户端。联合验收 `scripts/tahoe_system_metal.py --link-display --temporary-system-trial` 还需传账号和主机指纹，主屏失败时保留 `linked-clients.json` 而不生成 `passed.json`。
2. [WindowServer 仍被拒载](evidence/2026-12-14/system-service/cold/windowserver.json)。观察到的平台签名条件与 kext 批准独立。当前用户没有有效本地签名身份，普通 Developer ID 不构成平台签名证明。下一步应优先查证能被系统接受的设备驱动及显示集成方式，不要反复用同一份 ad hoc 插件尝试全局发布来证明合成。即使解决加载问题，还需看到 WindowServer 本身创建的队列、真实图层合成提交和回读、主屏关联及冷启动结果。
3. [客体现有驱动清单](evidence/2026-12-14/system-service/cold/builtin.json)中 AppleParavirtGPUControl 匹配 `106b:eeee`，Workstation 实际提供 `15ad:0405`，两者没有匹配。Apple 的 [Paravirtualized Graphics](https://developer.apple.com/documentation/paravirtualizedgraphics/) 方案需要虚拟化宿主也提供对应的服务。装有 Apple 的用户态 bundle 不等于存在适用的虚拟硬件或 Windows 后端。后续评价替代路线仍需保留 Windows Workstation 与 Reims 的目标。
