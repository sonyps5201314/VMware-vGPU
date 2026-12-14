# WindowServer 显示状态与 Reims 原生输出

本次针对 Windows Workstation 中的专用 Intel Tahoe 测试机。使用实际的 VMwareFramebuffer、现有系统授权和主屏关联，不读取其他进程的显存或窗口内容。测试源为应用自己的 CAMetalDrawable。窗口服务提供已提交的颜色状态和主屏刷新进度，应用进程使用 QuartzCore 生成图层绘制。两种工作分别计数，不能用颜色事务证明 WindowServer 已经用 Metal 合成桌面。

## 驱动与显示端

[1.17.0 发布记录](driver/passed.json)对应 `tahoe-driver/20261214-195235-323750`。客体 CUA 在系统设置完成批准，经重启核对目录驱动 UUID `DEB53E1C-7BDB-355C-A450-FEA1BFCCCF30`。现有应用默认保持原路径。选项 `--display-output` 由管理员的启动控制连接在激活前开启。只关联同一次发布、同一个已获准的显示管线任务提交的颜色表及其成功刷新过的实际模式。未绑定、未提交或已撤销时不提供有效状态。颜色表摘要用于对齐各处记录，不充当身份凭据。

[驱动状态](../../../guest-macos/kernel/JKVgpuCatalog/DisplayOutput.hpp)只接收当前实测的线性 RGB 后置表，最多 1024 项。内核不会将其他硬件已经应用的非线性校正重复施加到应用图层，也不将未支持的请求误报成功。四个 256 项的 `DISPLAY_COLOR` 分段经 Reims 的 `PRESENT_SURFACE` 保持当前表面并取得完成应答。Windows 使用 Reims 原生显示读取绘制到 BGRA8 输出，保留应用 alpha 和行尾填充，再经 VMnet8 分块送回原表面。使用的接口见[锁定版本的 C API](../../../reims-vgpu/crates/reims-vgpu-c/include/reims_vgpu.h#L1104-L1128)。

硬件校准初次按 2059 的宽度请求原生模式，设备返回了 2048。现按 256 字节对齐的图层行距设置工作宽度。实测主屏可见区 2059 × 1372，VMware 行距 8256，图层行距 8448，原生工作宽度 2112，保证最右侧 11 列都进入结果。[独立校准](hardware.txt)中直通、反转红色并清零蓝色、恢复三种输出逐字节一致。平方曲线与理想数学值存在最大一个色阶的偏差。仅校准程序的平方曲线红通道允许该差异，所有实机 VIX 与有效 BGRA 摘要继续要求完全一致。

## 实机对照

- [旧命令回归](online/stopped.json)为 `system-service-20261214-195956-875865`，普通 1920 × 1080 的五幅画面沿原操作 9 返回。
- [第一轮主屏](initial-primary/animation/verified.json)为 `system-service-20261214-200121-553710`。协议 RGFXM8 中颜色表随图层抵达。WindowServer PID 203 提交 5 次颜色事务，图形服务 PID 951 取得第 5 代。应用 PID 1015 的五次全屏输出全部通过，宿主返回 57,953,280 字节，VIX 核验 14,124,740 个可见像素。该版显示对象属于单独的应用队列。
- `cabdb80` 起，RGFXM9 用单独的控制通道和独立的 Reims 显示线程。控制通道每 200 毫秒查询最近一次已提交状态，可能合并前后紧邻的更新，不宣称逐条转发所有历史事务。只有服务取得显示确认后才对尺寸吻合的全屏 BGRA8 图层开放操作 12。图层不得携带新的颜色表。窗口尺寸不同或状态不可用时保留普通回读，不能作为全屏验收成功。普通模式的 [8 会话复测](release-online/stopped.json)为 `system-service-20261214-201121-120346`，双队列、故障隔离、纹理、Core Animation 和原版示例 103 帧通过。

[双进程全屏试验](shared/stopped.json)来自 `system-service-20261214-201237-578233`，实机命令退出码 0。主屏设备 4294968503。WindowServer PID 203 的颜色状态由图形服务取得，控制应答 7 在第一条应用队列建立前返回，对应颜色代次 5、事务 5、1024 个表项、摘要 3392502109 和刷新计数 114。[进程 1149](shared/animation/verified.json) 观察到刷新计数 124 至 128，[进程 1193](shared/repeat/verified.json) 观察到 132 至 136。两个进程各五幅 2059 × 1372 图像的 VIX RGB 和有效 BGRA 摘要逐帧相符，共 28,249,480 个可见像素。原始[宿主应答](shared/host.txt)和[客体回收](shared/provider.txt)均已保留。四个连接均正常结束，[启动任务已移除](shared/boot/removed.json)。[窗口服务自己的 GPU 队列](shared/transactions.json)仍为空。

### 本轮双进程命令

仅用于已配置的测试机。需要已有的同版在线构建。该模式会重启 Tahoe，并短时使用无边框全屏窗口。

```powershell
$python = '.\artifacts\ssh-env\Scripts\python.exe'
$config = Get-Content -LiteralPath '.\artifacts\cua-guest\connection.json' -Raw | ConvertFrom-Json
& $python -X utf8 -u scripts/tahoe_system_service.py --user $config.user --host-key $config.host_key --primary --surface-client --display-output --verify-output-reuse --verify-hotplug --verify-core-animation --verify-queues --seconds 46 --slots 4 --build system-service-20261214-201121-120346
& $python -X utf8 -m unittest discover -s scripts -p test_display_output.py
```
