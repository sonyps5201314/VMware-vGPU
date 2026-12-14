# Tahoe 内核调试与开机留证

仅用于本机的 `F:\Virtual Machines\VMware-vGPU-Tahoe26\macos.vmx`。Workstation 26.0.1 和 Intel macOS 26.7.3 已实测。启用后 VMware 把 COM1 写到 [jk-tahoe-console.log](F:/Virtual%20Machines/VMware-vGPU-Tahoe26/jk-tahoe-console.log)，同时在本机回环端口 48864 等待调试器。无需客体已有 IP、SSH 或 VMware Tools。开发机上的其他本机进程也可能连接此端口，应在可信环境使用。不要开启远程监听或端口转发。调试器附加时会暂停虚拟机，采样会改变时序。GDB 采样脚本不下断点、不写寄存器、不修改客体内存。

## 卡住时先保留现场

在仓库根目录执行。第一次执行 `sample` 前原发布进程可以继续等待。若已有交互调试器连接，请直接在该会话中查看线程。

```powershell
$python = ".\artifacts\ssh-env\Scripts\python.exe"
& $python -X utf8 scripts/tahoe_debug.py status
& $python -X utf8 scripts/tahoe_debug.py sample --count 3
```

- `status` 核对 VMX 的完整路径、活动进程、监听地址、端口和 vCPU 数，摘要列出最近一次引导的串口阶段。它不暂停客体。
- `sample` 每次独立附加并脱离，结果在 `artifacts/tahoe-debug/capture-*`。先核对原始文本的 `JK_DETACHED`，以及采样 JSON 中的 `detached`。每次记录四个 CPU 的执行位置。只在 64 位内核上下文里沿帧指针读取返回地址，最多 32 层，距离栈顶最多 16 KiB。在栈切换、帧指针省略或不可读时停止。不能据此枚举所有休眠线程或锁持有者。
- 另存当时的 `vmware.log`、`jk-tahoe-console.log` 及本次发布的 `progress.json` 到本机忽略目录。保留采样和启动会话之间的对应关系。完整串口可能包含路径、设备标识及系统消息，不应直接提交 Git。不要只凭一帧进度条或一次 SSH 超时重启。
- 当客体仍在同一次启动且已加载相同驱动时，可用 `index` 重新生成索引，再执行 `resolve`。若已重启，旧的 `.frames.json` 应单独保留。跨启动只能提供同构建的 XNU 候选符号，不能用新引导的扩展地址证明旧引导调用关系。

```powershell
& $python -X utf8 scripts/tahoe_debug.py index
& $python -X utf8 scripts/tahoe_debug.py resolve --record $sampleJson
```

其中 `$sampleJson` 是采样时打印的 JSON 完整路径。调试器也可交互使用，以下命令会让测试机停在当前位置。核对完后执行 GDB 的 `detach` 和 `quit`。

```powershell
& "D:\msys64\mingw64\bin\gdb.exe" -nx -q -iex "set auto-load off" -ex "set architecture i386:x86-64" -ex "target remote 127.0.0.1:48864" -ex "info threads"
```

宿主 GDB 没有自动装入 XNU 的展开信息。不要直接把无符号的 `bt` 输出当成可靠的调用栈。VMware 日志也给出 LLDB 命令 `gdb-remote 48864`，本次实际验收用 GDB。Apple 的 [KDK 调试流程](https://developer.apple.com/documentation/apple-silicon/debugging-a-custom-kernel-extension)是独立方案，当前未安装匹配 KDK。没有开启 KDP 网络调试。

## 识别启动阶段

| 实际记录 | 能说明什么 |
| --- | --- |
| VMware 的 EFI 启动事件、串口 `#[EB\|LOG:INIT]` | 分别确认尝试引导 OpenCore 和已进入 Apple 引导器的日志阶段。缺少后者不独立证明 OpenCore 出错。 |
| `HANDOFF TO XNU`、`kprintf initialized`、Darwin 版本 | 区分发起交接与 XNU 已开始输出。保留每轮的实际内核偏移。 |
| CPU、启动盘、VMwareGfx 记录 | 对齐宿主 SATA 初始化和客体驱动进度。串口可有多核交错或缺行，不能根据单条缺失否定加载。 |
| `JKVgpuCatalog start enter`、`registering`、`ABI 1 ready` | 分别定位自研目录驱动进入 start、调用 registerService 之前和返回之后。更早的模块装载、静态初始化仍须结合栈分析。 |
| `JKVgpuDeviceControl publish` 和 `retire` | 由显式发布控制服务的客户端触发。常规启动不应有这些标记。 |
| 多次样本落在同一调用链 | 结合各 CPU 的状态及最后阶段定位停滞。全部 CPU 停在空闲栈可能是正常等待。需要结合其他证据才能判断竞态、死锁或等待设备。 |

## 已复现的机型信息等待

[2026-12-14 的故障记录](../evidence/2026-12-14/prelogin/stall/summary.json)中，XNU 已开始执行，Lilu 1.7.2 在启动期反复读取机型信息。内存中的扩展 UUID 与已安装文件相同。两个相隔约 100 秒的 CPU 样本经过同一对调用点，读取到 Model，尚未读取到 board-id。现场快照有 100,150 行重试信息，尚未出现主盘和自研驱动启动阶段。此前两次类似故障没有调用栈，不能据此追溯定因。

该机正常启动后设备树根节点已有 `440BX Desktop Reference Platform`。现已用 [OpenCore DataHub](https://github.com/acidanthera/OpenCorePkg/blob/master/Docs/Configuration.tex#L5180-L5186) 将相同字段提前发布到 `/efi/platform`，适应 [Lilu 1.7.2 的读取时序](https://github.com/acidanthera/Lilu/blob/1.7.2/Lilu/Sources/kern_devinfo.cpp#L509-L589)。保留原机型、SMBIOS 和启动策略。使用以下命令核对当前已启动会话，`efi_board` 和 `model_matches` 应均为真。

```powershell
& $python -X utf8 scripts/tahoe_debug.py board-status
```

`board-on` 写入该机的早期主板字段，`board-off` 单独撤回。两者都要求已登录、没有图形试验在运行且配置与本机备份或已知组合完全一致。命令只改下一次引导配置，正常重启后再查 `board-status`。执行 `guest-off` 会保留主板设置，单独执行 `board-off` 也会保留当前日志设置。若要同时恢复原有客体配置，先执行 `board-off` 再执行 `guest-off`，宿主调试开关按下节在关机时恢复。

## 配置与恢复

备份在本机 `artifacts/tahoe-debug/original.plist` 和 `original.vmx`。启用只修改引导日志、串口和调试开关，保留原有启动策略和磁盘链。[OpenCore 配置说明](https://github.com/acidanthera/OpenCorePkg/blob/master/Docs/Configuration.tex)中的日志目标置为 9。XNU 的 [串口模式](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/console/serial_protos.h)使用只输出的 `serial=1`，另加 `-v debug=0x8` 启用[早期内核输出](https://github.com/apple-oss-distributions/xnu/blob/main/pexpert/i386/pe_kprintf.c)。`boot-args` 由本机的 OpenCore 配置在每次引导时写入。切换流程如下。

1. 在客体已登录且没有活动图形测试时，执行 `& $python -X utf8 scripts/tahoe_debug.py guest-on`，恢复时改成 `guest-off`。
2. 正常关机，在 Workstation 关闭这台已关机虚拟机的标签页。保留其他虚拟机，勿删除锁文件。
3. 执行 `& $python -X utf8 scripts/tahoe_debug.py host-on`，恢复时改成 `host-off`。此步骤只在关机时操作 VMX 中的对应项，不回滚磁盘和快照。
4. 正常启动。首次启用后运行 `status`、`index` 和 `sample`。停用后确认对应进程不再监听该端口、客体已恢复原启动参数。诊断模式会降低部分启动与日志操作的性能。

发布与主屏启动的等待循环只在检测到这套配置、出现新的 EFI 事件且仍未连通时尝试自动采样。出现新的串口阶段或新的 AHCI 端口后重新开始观察，早期等待至少 45 秒，已发现启动盘、图形驱动或目录驱动后等待至少 105 秒。每次引导最多三组采样，间隔至少 12 秒。若调试工具超时会保留阶段和程序名，GDB 超时另存部分输出，脱离状态按未确认处理。本轮不再自动附加，正常连接恢复流程继续。自动采样不执行硬复位。详见[调试实证](../evidence/2026-12-14/boot-trace/README.md)及[后续超时记录](../evidence/2026-12-14/display-completions/debug-timeout.json)。
