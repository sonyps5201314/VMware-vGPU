# VMware Workstation 上移植 Reims vGPU 时如何选择传输方式

2026-12-13 · Windows x64 宿主 · x86-64 macOS 客体 · 目标为复用 Reims 的 Metal 前端和 Vulkan 后端

**建议先验证一批命令从提交到 GPU 完成的全程。** 宿主端若已能接收自定义消息，Backdoor HB 可作为批次通知或小包传输的候选。若坚持原版 VMX 加独立 Windows 渲染进程，先用可用的双向连接建立基线。两种情况下都可以先把资源留在宿主，用资源编号、偏移和长度引用，不必先实现任意客体地址翻译。

这份记录补充[安装器 Backdoor RPC 的线程分析](VMware-Backdoor-RPC.md)。上一份分析确认的是已注册命令的回调线程。它没有证明 VMX 能自动把自定义命令交给一个外部程序。

## 1. 本机高带宽接收路径的复制证据

分析对象是 `C:\Program Files\VMware\VMware Workstation\x64\vmware-vmx.exe`，26.0.1 build 25688693，首选基址 `0x140000000`。SHA-256 为 `E7857FF22BBCC6AA04AAD1FC0B67971D933116F74B8D18D21C175803CD4594E9`。

| 静态 VA | 从反汇编和导入表核实的行为 |
|---|---|
| `0x140127130`–`0x140127192` | 申报长度和 `0x10000` 比较。常规入站消息按 64 KiB 设计。超过时还有协议专属判断，不能将其视作全部协议的绝对上限。 |
| `0x14012721F`、`0x140127257` | 缓冲容量不足时调用 `realloc`，把缓冲区地址保存在通道对象的 `+0x20` 字段。 |
| `0x1401260CD`–`0x1401260DF` | 高带宽客体到宿主路径用总长度减剩余长度，得到本段的写入偏移，然后调用复制函数。 |
| `0x140A05A70` → `0x140A36DE8` | 跟随跳板并核对 PE 导入表，目标是 `VCRUNTIME140.dll!memcpy`。 |
| `0x1401260E4`–`0x140126153` | 扣减剩余长度。收齐后补终止字节，将通道缓冲区指针和总长度传给协议回调。 |
| `0x1400EC8F1`、`0x1400ECA19` | RPCI 执行命令表回调，返回后准备回复。此处没有公开给外部渲染进程长期持有的共享页句柄。 |

高带宽入站的关键指令摘录如下。中间省略部分指令。

```asm
1401260CD  mov  ecx,dword ptr [rbx+18h]
1401260D0  mov  rdx,qword ptr [rsp+60h]
1401260D5  sub  rcx,rax
1401260D8  add  rcx,qword ptr [rbx+20h]
1401260DC  mov  r8d,ebp
1401260DF  call 140A05A70
1401260E4  sub  dword ptr [rbx+1Ch],ebp
1401260E7  je   1401260F7
...
14012610D  mov  r9d,dword ptr [rbx+18h]
140126111  mov  r8,qword ptr [rbx+20h]
...
140126153  call qword ptr [140A37ED0h]
```

与同构建备份对照，以上高带宽处理函数、长度处理、协议长度判断、Backdoor 批量 I/O 包装和复制跳板所检查的字节范围一致。能证明这里至少一次 CPU 复制，无法据此给出端到端复制次数或传输速度。

公开实现中，[Message_Send 和 Message_Receive](https://github.com/vmware/open-vm-tools/blob/master/open-vm-tools/lib/message/message.c) 先交换消息长度和状态，协商 HB 后可成块收发负载。[RpcOut_send](https://github.com/vmware/open-vm-tools/blob/master/open-vm-tools/lib/rpcOut/rpcout.c) 依次发送和读取应答。长期使用通道可以省开关通道的成本，仍有应答、分派和复制成本。[guest_msg_def.h](https://github.com/vmware/open-vm-tools/blob/master/open-vm-tools/lib/include/guest_msg_def.h) 定义常规入站上限。

## 2. Reims 已经把命令、数据和通知分开

| Reims 原有功能 | 改成消息传输后仍需解决的问题 |
|---|---|
| PCI 设备及驱动绑定 | 原版 x86-64 驱动通过同一个 IOPCIDevice 提供帧缓冲和加速器。OpenCore 加载驱动不能凭空创建该设备。另选传输需要适配客体驱动与显示服务。 |
| BAR 0 寄存器和 BAR 4 门铃页 | 让宿主知道哪条队列有新工作。可用批次消息代替一部分通知，仍需处理队列满、顺序和唤醒。 |
| BAR 2 设备内存 | 保存环形队列、命令正文及部分暂存数据。只传门铃或偏移时，两端必须已有同一份内容。 |
| Shared pool 和客体 RAM 范围 | Shared pool 在 API 中可选。没有它时，Reims 仍会利用设备区域或客体进程页。要彻底去掉共享映射，需要改资源的读写、上传和回读路径。 |
| 完成环和中断 | 向客体分别报告已提交、已调度和已完成。将 RPC 成功返回当成 GPU 已完成，会导致缓冲过早复用或读回过期内容。 |

依据为 Reims 的 [QEMU 设备说明](https://github.com/steelbrain/reims-vgpu/blob/master/docs/qemu.md#the-reims-graphics-device)、[驱动设计](https://github.com/steelbrain/reims-vgpu/blob/master/docs/graphics-kext/design.md)、[协议结构](https://github.com/steelbrain/reims-vgpu/blob/master/crates/reims-vgpu-graphics/src/wire.rs)和 [C API 的内存约定](https://github.com/steelbrain/reims-vgpu/blob/master/docs/api.md)。Windows 后端可以使用 section 和 event 句柄，仍需虚拟机平台建立客体可访问的对应区域。

**建议从资源编号开始。** 例如资源 17 的第 4096 字节起更新 256 字节。宿主有旧副本时，发送编号、区间和新的 256 字节即可。已建立共享映射且双方按约定同步时，才可以只传编号和区间。若客体把数据写到了仅自己可见的内存，单独传区间不能让宿主得到这些字节。共享的 CPU 内存也不保证物理 GPU 可以直接导入或以合适的纹理布局使用。

## 3. VMware 原生图形路径中值得复用的设计

[Mesa 的 SVGA3D 文档](https://docs.mesa3d.org/drivers/svga3d.html)说明了用户态 svga 驱动和内核 vmwgfx 的分工。Linux 的 [vmwgfx_msg.c](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/vmwgfx/vmwgfx_msg.c) 有 RPCI 和 HB，用于 GuestInfo、日志等消息。[vmwgfx_execbuf.c](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/vmwgfx/vmwgfx_execbuf.c) 则通过 FIFO 或命令缓冲提交图形批次，随后设置 fence。[vmwgfx_cmdbuf.c](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/vmwgfx/vmwgfx_cmdbuf.c) 写命令缓冲寄存器，[vmwgfx_mob.c](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/vmwgfx/vmwgfx_mob.c) 管理让设备可见的内存对象。原生 SVGA 接收其规定的命令，不能直接执行 Reims 的协议。

## 4. 本机的 macOS 通道前提

本机 `darwin.iso` 的 `VMware Tools.pkg` 为 12.1.1。直接从镜像内偏移 270336 读取 2560123 字节，包的 SHA-256 为 `186723ed67c20c733c162b3c28f8d44fb876d9fa963eb7fad75d43da0f020e70`。XAR 载荷的归档校验值一致，解压读取 CPIO 直至 TRAILER，共 150 项含结束项。实际安装载荷中找到的扩展目录为 `VMwareGfx.kext` 和 `vmhgfs.kext`。`VMwareVMCI.kext`、`vsockets.kext` 名称仅见于卸载脚本。不能据此认定目标 macOS 已有可用的 VMware VMCI Socket，也不能排除其他来源的驱动。未启动客体验证连通性。

## 5. 最小验证和选型

1. 如果没有自定义 VMX 接收端，独立 Windows 渲染进程先用一条可验证的长连接做基线。若已有宿主接收端，用同一批次格式对比持久 RPCI。暂时只做离屏渲染，不依赖 WindowServer。
2. 验证创建资源、一次局部更新、一批绘制、异步完成通知、读回校验和资源复用。加入两个队列交错提交，确认 GPU 完成前不覆盖或释放数据。
3. 分开测空批次往返、4 KiB/32 KiB 命令批次、连续 4 MiB 资源上传和回读。记录 p50/p99、每帧往返次数、每秒复制字节、宿主 vCPU 占用和 GPU 完成耗时。四种工作量使用同一后端，避免把驱动编译时间算成通道差异。
4. 若复制主导，再加入受控共享区域。若同步往返主导，先扩大批次、减少等待、保留异步完成事件。不要在 vCPU 回调里等待每次渲染结束。

本次核对到协议和静态实现，尚无两种通道的性能对比实测，也未验证原版 Workstation 向第三方程序开放自定义 RPCI 处理器。

## 6. Tahoe 26.7.3 上的实际并行传输

在 `0172967` 中，四条队列可共用一个客体服务、一条 VMnet8 TCP 连接和一个 Windows 后端进程。应用使用私有 Metal 插件和 Apple IOGPU 设备基类。跨虚拟机的请求没有传递客体指针，目标资源由各自上下文中的对象编号和范围标识。当前实现仍在应用与客体服务之间，以及客体与宿主之间传输实际数据。

| 位置 | 持有的状态 | 交互方式 |
|---|---|---|
| macOS 应用 | 本进程 384 KiB 的提交、完成和数据区，独立的 Reims 资源与回调 | 本地 Unix 套接字发送 RGFX07 操作 |
| macOS 图形服务 | 唯一的 JKVgpuMetal 驱动窗口，四个独立的 96 KiB 分段 | 从专属分段收发命令。大应答分块转发，分段末尾 16 字节用于核对边界 |
| Windows 收包线程 | 每队列的下一序号、关闭状态和有容量上限的消息通道 | 检查队列号、序号和请求长度，分派到对应工作线程 |
| Windows 渲染线程 | 每线程独立的 Reims 设备、提交环和对象表 | 处理一条队列，锁定共享传输流写完整个应答帧 |

[客体端](guest-metal/Multiplex.hpp)与[宿主端](src/multiplex.rs)使用小端序。客体服务先发送七字节 `RGFXM1\n` 和 32 位队列数，范围为 2 到 4。后续帧头由三个 32 位值组成，依次为从 1 开始的队列号、该队列内的序号和正文长度。每个 Windows 工作线程先在本地构建 RGFX07 握手和能力查询，响应序号 0 和 1 分别对应种子和能力页。全部能力页相等后才接收应用。序号 2 开始转发操作。每条队列同时最多有一个待回复的数据包，包内可包含多个命令。一次正常关闭使用操作 6 和 `RGFXPASS` 回执。

应用提前退出时，服务先收完该队列尚未接收完整的应答，再发送正文长度为零的取消帧。工作线程销毁本队列的设备后回送零长度确认。其他队列的序号保持独立。应用进程退出已经实测，整个后端失联、协议错误及 GPU 设备丢失仍可能结束整组会话。

当前宿主程序为验收保留了每条队列双向各 32 MiB 的记录上限。队列数在连接建立时固定，退出后不复用。Windows 的记录还包含各线程本地构建的握手和查询，统计实际链路流量时应另外计算帧头并排除本地生成的数据。此实现尚无与 Backdoor RPC 的同工作量对照，也没有建立宿主与客体间的零拷贝共享页。

[并行验收和对照](evidence/2026-12-13/multiplex/multiplex.json) · [正常退出](evidence/2026-12-13/multiplex/normal-provider.txt) · [提前退出](evidence/2026-12-13/multiplex/abandon-provider.txt)

## 7. 持续服务与队列复用

[持续服务](src/live.rs)使用 `RGFXM2` 握手。连接参数指定并发上限，取值 1 至 4。一次连接中应用总数无需事前指定。客体服务保留驱动映射，Windows 保留同一连接和固定数量的工作线程。建立连接时临时打开一个 Reims 设备预取能力页，随后释放。每一代队列第一次实际提交时才在对应线程上创建自己的 Reims 设备，再核对设备能力页。

帧头仍为三个小端 32 位数。首字段为队列编号，0 保留给服务控制，其他值按下式使用。

```text
队列编号 = 1 + 槽位下标 + 4 × 复用次数
分段起点 = 槽位下标 × 98304
```

每代队列有独立序号。宿主拒绝上一代、跳代、重复或乱序的包，客体按同一编号核对应答。新一代重新建立上下文、对象表和统计，旧分段在重新交付前清零。驱动窗口仅在服务进程映射。空闲时没有应用持有工作队列，服务也可以继续处理只读能力查询。满载时仍允许设备查询，新建队列会返回空值。

与固定组验收的差异包括以下几点。

- 持续服务不收集整条原始字节流，宿主边接收边展开批次并更新 SHA-256。正常应用的请求摘要和客体 IOSurface 摘要对照已归档的 RGFXM1 结果，长队列另用 Python 生成预期字节并计算回读摘要。
- 32 MiB 的单向采集上限、8,192 个请求和 2,048 条命令的短测试限制仍适用于原模式。持续服务使用 32 位帧序号并按每帧最多八次提交限制命令数。它保留尺寸、对象生命周期、栅栏旋转和命令顺序检查。
- 客体空闲十秒发出保活请求。服务收到管理输入 `Q` 或标准输入关闭时撤销监听，保留已接入的队列。最后一个应用结束后，Windows 等待工作线程退出才发送停止确认。若应用长期不退出，正常排空也会一直等待。
- 该服务仍使用项目专有协议和私有 VMnet8 测试网络。单个应用中断有单独的取消路径。宿主断开、图形上下文失败或协议错误仍可能影响整个连接。没有把驱动映射直接提供给 Windows 进程。

[持续服务验收](evidence/2026-12-13/live/live.json) · [空闲期间的 TCP 连接](evidence/2026-12-13/live/connection.json) · [客体接入与回收](evidence/2026-12-13/live/service.txt) · [宿主处理记录](evidence/2026-12-13/live/host.txt)
