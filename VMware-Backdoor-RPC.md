# VMware Backdoor RPC 由哪个线程执行

2026-12-12 · Windows 版 Workstation 26.0.1 build 25688693 · Server 2003 x86 · VMware Tools 10.0.12

**结论**　这次安装状态上报由客体 `setup.exe` 的调用线程同步发起。VMX 收齐命令时，负责该次 I/O 的宿主 `vmware-vmx.exe!vcpu-N` 线程在自己的调用栈内执行 RPCI 回调，并更新安装状态。第一轮重试测试记录的是 `vcpu-3`。处理这条命令不需要切换到 `vmx` 主线程、RPC 工作线程、GUI 进程或客体 `vmtoolsd.exe`。

**原会话有一处误读**　宿主日志的 `received "5"` 打印的是 VMX 内部函数收到的整数。按本次 MSI 调用路径，客体发的是安装错误信息和 `toolinstall.installerActive 0`。宿主在安装尚未正常结束时把这个 `0` 解释为安装器已停止活动，生成结果 `5`，再映射成 `21004`。

[会话原日志摘录、IDA 指令和文件比对清单](VMware-Backdoor-RPC-evidence.txt)中的 G0–G4 对应客体，H1–H8 对应宿主。以下地址为静态 VA。客体基址为 `0x400000`，宿主为 `0x140000000`。

## 1. 区分两种上下文和两层 RPC

```text
客体 Windows                         宿主 Windows
setup.exe 的当前线程                 vmware-vmx.exe 的 vcpu-N 线程
                                     进入 RunVM，运行这个 vCPU
执行 Backdoor I/O ──→ VMM 处理 ──→   返回 VMX 用户态，分派当前请求
                                     GuestMsg 收齐这条命令
                                     RPCI 查表并直接调用 installerActive
                                     生成结果 5，向 ConfigDB 写入 21004
                                     暂存应答，返回 vCPU 运行循环
继续执行，随后读取应答 ←───────────   再次运行这个 vCPU
```

- **客体与宿主**各有自己的进程、线程和地址空间。宿主不使用客体线程的栈。VMM 在两侧之间转换执行环境，宿主 vCPU 线程可以沿原有调用栈继续执行。期间仍可能被系统抢占、等待锁或迁移到别的物理核心。
- **VMM 与 VMX 的内部请求**负责把需要用户态处理的虚拟设备操作交给 VMX。下文的 `327` 是该版本的 Backdoor 分派号。
- **客体与 VMX 的 RPCI 消息**承载 `toolinstall.installerActive 0` 等命令。一次 RPC 包含多次 I/O。回调发生在带来最后一段有效载荷的宿主 vCPU 线程上。不能据此断言开通道、传输、读取应答和关通道始终由同一 vCPU 完成。

## 2. 当时实际发生了什么

Antigravity 会话 `BlueScreen Diagnosis and SSH Issue`，ID `3356ea16-67c5-45e1-b17f-2cf2f37a3345`，引文来自 `steps.idx = 1529`。测试目录已不在原位置，下面采用该会话中保留的命令输出。时间均为 2026-12-10 UTC。

| 时间 | PID 21232 的线程 | 第 1504 步中的原日志行和事件 |
|---|---|---|
| 03:50:09.505 | vcpu-5 | 2801–2803，镜像复制结束，向客体发出 `upgrader.run`，进入 INSTALLING |
| 03:50:10.769 | vcpu-3 | 2807，进入 installerActive 回调 |
| 03:50:16.405 | vcpu-3 | 2808–2812，再次进入该回调，记录 `received "5"`，进入 IDLE，更新计数 |
| 03:50:16.421 | vcpu-3 | 2813，写入 `toolsInstallManager.lastInstallError = "21004"` |
| 03:50:19.653 | vcpu-3 | 2814，再次进入 installerActive 回调，与等待三秒后重试的记录吻合 |

第 1502 步第 136–140 行记录了第一轮 `setup.exe` 退出码 `1601`、`msi.dll` 从 `2.0.3790.0` 变为 `3.1.4000.2435`，以及包装程序等待三秒再试。第 808、1345 步另有两次失败，PID 分别为 33652、13028，两次从回调到写入均为 `vcpu-15`。PID 是进程号，数字 3 和 15 是虚拟处理器编号。日志没有给出此次调用的宿主 Windows TID。

决定先后关系的是下面的调用顺序。日志中相隔的 16 ms 不能当成 RPC 耗时，也无法单独证明是哪个客体进程发出的消息。

## 3. 客体中的发送点

| 位置 | 观察结果 |
|---|---|
| `0x41141F`、`0x411424` | Tools 安装开始时发送 `toolinstall.installerActive 1`。 |
| `0x413C3D` → `0x40A600` | 包装函数在 `0x40A698` 调用 `MsiInstallProductW`。保存其返回值至 `var_26B4`，在 `0x413C4F` 把 `var_26D3` 置 1。 |
| `0x414099`–`0x4140AF` | 用同一返回值格式化并发送 `info-set guestinfo.toolsInstallErrCode %u`。代入这次的退出码得到 `1601`。 |
| `0x4140BA`、`0x4140BF` | 发送固定字符串 `toolinstall.installerActive 0`，等待发送函数返回。 |
| `0x4140C7`–`0x4140D5` | `var_26D3` 非零时跳过 `toolinstall.end 0`。该字符串存在，不能仅凭它认定这次发送了这条命令。 |
| `0x414194`、`0x414258` | 之后才打印并返回同一个退出码。外层包装程序等到退出时，宿主回调已经执行。 |

`0x40B270` → `0x440E70` → `0x440CE0` 打开 RPCI 通道，`0x440BD0` 先调用 `0x452D80` 发送，再调用 `0x452F30` 收取并检查回复，最后返回上层关闭通道。调用者即使不保留回复正文，也会执行接收操作。

控制操作使用端口 `0x5658`，实际 `in eax, dx` 在 `0x4532AB`。负载可通过普通消息分段传送，也可在协商后使用 `0x5659`，分别走 `0x453341` 的 `rep outsb` 和 `0x4532F1` 的 `rep insb`。这次日志没有记录协商结果。VMware 的公开 [rpcout.c](https://github.com/vmware/open-vm-tools/blob/master/open-vm-tools/lib/rpcOut/rpcout.c#L220-L262) 和 [message.c](https://github.com/vmware/open-vm-tools/blob/master/open-vm-tools/lib/message/message.c#L182-L319) 可交叉核对发送、接收及两种传输的关系。

## 4. 宿主为何能在 vCPU 线程直接完成

| 核对位置 | 关键动作 |
|---|---|
| H1、H7 | `0x1405FE1E0` 为各个 vCPU 生成 `vcpu-%d` 名称和寄存器上下文。`0x140612F10` 等通过线程创建包装函数启动 `0x1406131A0`，底层为 `CreateThread`。线程入口调用 `0x1400A0B30` 将 `N+1` 写入 TLS 偏移 `0x2ED4`。Backdoor 的寄存器读取函数 `0x1406165F0` 用同一偏移取回编号，减一后选择该 vCPU 上下文。 |
| H1、H2 | `0x140636BD0` 取得当前 vCPU 的 `userRpcBlock`。`0x140636C22` 调用封装了 `IOCTL_VMX86_RUN_VM` 的 `0x1400CF840`。返回的请求号保留在 EBX，经 `0x140636C9A` 直接传给 `0x140613590`。处理完普通请求后回到循环。 |
| H2、H8 | 分派表按 `0x140E6F070 + (请求号 − 300) × 16` 寻址。请求 `327` 的表项在 `0x140E6F220`，指向 `0x140448860`。另两个调用点也以 `327` 经 `0x1400333E0` 进入同一分派函数。 |
| H2、H3 | 普通消息注册为命令 `30`，由 `0x140125BB0` 分派，非空消息的最后一段在 `0x140126ED0` 处理。高带宽入口经 `0x140446520` 调用 `0x140125EC0`。两条路径分别在 `0x14012703E`、`0x140126153` 直接调用已注册的协议回调。 |
| H3、H4 | `0x1400EE48A`–`0x1400EE4A2` 把 RPCI 与 `0x1400EC630` 绑定。后者逐项匹配命令，在 `0x1400EC8F1` 调用命令表内的函数。返回后才在 `0x1400ECA19` 为 Backdoor 通道暂存回复。命令处理和回复读取属于两个阶段。 |

`__guard_dispatch_icall_fptr` 是这些函数指针调用经过的间接调用入口。这里能看到调用返回后直接使用返回值、生成回复的代码。没有把安装命令放到另一线程等待执行的步骤。

第 1447 步明确记录了 PID 13028 的 `Monitor Mode: CPL0`。第 1504 步的克隆机 PID 21232 没有留下模式行，因此图中采用本机可核对的原生 RunVM 路径说明机制。该克隆机日志直接支持线程归属，无法据此唯一确定其底层入口。关于 VMM 和宿主切换的历史架构可参阅 [Bugnion 等人的 Workstation 论文，第 6.1 节](https://www.cs.columbia.edu/~cdall/candidacy/pdf/Bugnion2012.pdf#page=16)。

## 5. 为什么先出现 21004

`0x1400FDD0E`–`0x1400FDD2D` 把 `toolinstall.installerActive` 注册到命令表第 10 槽，对应函数 `0x1400FE1B0`。处理函数先写通用日志 `entering installer is active`，这句话在参数为 `0` 时也会出现。

1. `0x1400FE1FA` 确认参数为单个字符 `0`。在本次符合结束条件的安装状态下，`0x1400FE25C` 把 `5` 放入 ECX，`0x1400FE264` 调用 `0x1400FCF60`。另一个参数 `100` 走不同的结果分支。
2. `0x1400FCF86` 调用 `0x1400EF8F0`。在那里 `%s received "%d"` 的数值来自上一步的整数实参。该处没有从 RPC 字符串解析数字 `5`。
3. 本次日志是 IDLE 路径。VMX 内有两个能产生同类 IDLE 日志的分支，均调用 `0x140112BC0`。其 case 5 在 `0x140112BF6` 返回 `21004`，即 [VIX_E_TOOLS_INSTALL_CANCELLED](https://github.com/vmware/open-vm-tools/blob/master/open-vm-tools/lib/include/vix.h)。仅凭这个枚举不能判断有人点击了取消。
4. `0x1400E95A0` 经 `0x1400AA2F0` 调用 `0x1400B1C10` 更新配置，`0x1400AF660` 打印 ConfigDB 日志。这里的结论截至 VMX 配置更新，未跟踪 GUI 刷新、磁盘持久化或其他设备的后续动作。

## 6. 复核范围

- 本次为历史日志与本机二进制的静态交叉核对，未重启虚拟机、复跑安装或采集当时的指令跟踪。发送内容来自安装器控制流与已记录的返回值，原始日志没有逐包载荷、客体线程号或完整调用栈。
- `winPreVista.iso` SHA-256 为 `419239C7E2190FA4711F1F79FDAB409B5E0DF4ADC0A4DD590F4E1756F5CAAD0C`。根目录 `setup.exe` 版本 `10.0.12.14792880`，SHA-256 为 `CA4F81DC260ED6F3B4C8FA1E0B02740D597559A8AD4A1D2FA45FA6E072802450`。
- 本机安装的 VMX 与同构建备份的整文件哈希不同。对照记录覆盖 42 个函数及一个表项，所选 17,581 字节逐段一致。历史进程没有留存整文件哈希，无法断言历史加载映像与当前样本逐字节相同。
