# JKLoadProbe

本实验检查 Tahoe x86-64 对未签名内核扩展的常规加载要求。扩展只在启动和停止时各打印一行消息并返回成功。它没有设备匹配项、用户客户端、网络或文件操作。扩展由系统的内核扩展管理器处理，没有加入 OpenCore。测试机本身的引导方式未改动。

在 Tahoe 命令行开发工具环境中用 `make check` 构建。产物在 `build/JKLoadProbe.kext`，测试机上的源码保存在 `~/JKLoadProbe`。构建目标跟随测试用的 SDK 版本。2026 年 12 月 13 日在 26.7.3（25G342）上使用 26.5 SDK 和 Apple Clang 21 构建。内核唯一外部依赖为系统 libkern 的 `_printf`。

## SIP 开启的对照组

- `sudo -kn /usr/bin/id -u` 退出码为 1，要求密码。SSH 会话通过本机管理员身份验证后，`id -u` 得到 0。不需要用户在图形界面输入密码来完成文件安装。
- `/Library/Extensions/JKLoadProbe.kext` 原先不存在。复制后文件属主为 root:wheel，二进制及 Info.plist 的 SHA-256 均已复核。
- `kmutil print-diagnostics` 返回 0，但正文报告签名错误，依赖检查通过。单看退出码会误判。
- 以 root 发出常规加载请求后，`kmutil load` 返回 29 并报告 `Bad code signature`。加载前后均未在 `kmutil showloaded --list-only` 中发现 `local.jk.JKLoadProbe`。原始记录中的 loaded_before、loaded_after 只保留与该标识符匹配的行。
- 观察控制台时未看到属于该扩展的授权框。签名失败不能作为免审批的证据，也无法推断改变 SIP 状态后的结果。

[构建及依赖记录](../../../evidence/2026-12-13/kext-probe/build.txt) · [签名、安装、加载与结果](../../../evidence/2026-12-13/kext-probe/sip-on.json)

## SIP 关闭后的首次加载请求

用户重启测试机后，`csrutil status` 报告 `disabled`。客体仍是 26.7.3（25G342），未加入 MDM。沿用原来安装的扩展，没有重新编译或复制文件。逐项核对二进制、Info.plist 的 SHA-256、属主和权限，均与对照组一致。

| 实测项目 | SIP 开启 | SIP 关闭，尚未批准 |
|---|---|---|
| 不用凭据缓存执行 sudo | 需要管理员密码 | 需要管理员密码 |
| SSH 认证后执行 id -u | 0 | 0 |
| kmutil print-diagnostics | 签名错误，依赖通过 | 签名错误，依赖通过 |
| root 执行 kmutil load | 29，签名错误 | 27，要求在系统设置中批准 |
| 请求返回后立即查询已加载列表 | 无此扩展 | 无此扩展 |

测试机桌面出现了针对 JKLoadProbe 的系统扩展提示，要求前往“隐私与安全性”批准。SSH 的 sudo 认证没有自动完成此项批准。该次观测截至首次请求返回，不推断后续认证方式和重启后的加载结果。

[关闭 SIP 后、批准前的命令记录](../../../evidence/2026-12-13/kext-probe/sip-off-before-approval.json)

## 用户批准并重启后

测试系统仍是 Tahoe 26.7.3 (25G342) x86-64，SIP 关闭。这组结果仅描述此测试机上的未签名扩展。

1. 用户批准原版后重启。启动日志中 kernelmanagerd 对该扩展的判断是 approved，同时还有一条 restricted lookup table 错误。首次读取已加载列表没有看到目标，不能仅凭批准状态推断启动成功。
2. 对原文件执行正常加载，命令返回 0。运行中的 UUID 与磁盘原件一致，内核日志出现 `JKLoadProbe 1.0.0 start`，确认入口已执行。
3. 正常卸载原版，返回 0，内核记录 `JKLoadProbe 1.0.0 stop`，已加载列表中不再有该模块。日志另有一条 UnloadNotification 错误，未影响上述两项核对。
4. 仅替换可执行文件。Bundle ID、版本 1.0.0 和 Info.plist 的每个字节均未变。加载返回 27，桌面再次要求批准 JKLoadProbe，已加载列表为空。内核日志里的 marked as loadable 不表示该版本正在运行。

| 样本 | 版本 | Mach-O UUID | 改动 |
|---|---|---|---|
| 原版 | 1.0.0 | A0A977A9-E58F-3F97-8E1C-E7F32C19617A | 一条启动日志 |
| code-only | 1.0.0 | D4C9F83F-0053-306D-A081-2FF5D5D4F53E | 改变启动和停止标记，增加一条 ready 日志 |
| version-only | 1.0.1 | E012970E-BAAC-3EF5-8B97-D003FB49E0A6 | 在 code-only 基础上更新模块版本和 plist 版本，__text 指令段相同 |

[源码变体生成器](variants.py)只生成源码。后两份在客体分别执行 `make check` 并取回二进制核验。[构建摘要](../../../evidence/2026-12-13/kext-probe/variant-builds.json)包含三个指令段的哈希。版本号也会写入模块数据区，所以只改版本会改变文件整体摘要。

[原版批准后的加载证据](../../../evidence/2026-12-13/kext-probe/approved-original.json) · [同版本代码更新的请求记录](../../../evidence/2026-12-13/kext-probe/code-only.json)。记录中的时间按客体时区，内核地址已隐去，日志只摘录与目标相关的行。用于判定的是已加载列表的 UUID 及启动标记。

## OC4VM 数据封包耗时

使用 [OC4VM 3.0.1](https://github.com/DrDonk/OC4VM/releases/tag/3.0.1) 的 Intel 发布介质作为只读母版。测试机的引导盘有两层快照，底层 opencore.iso 和发布版相比有 115 个扇区不同。用 7-Zip 分别读取两份底层文件，EFI 和 OC4VM 目录内的 694 个普通文件数据均一致。此比较未合并快照增量，也不涵盖文件系统元数据。

[封包验证程序](../../../scripts/oc4vm_media_check.py)在 Tahoe 的临时目录里为每份样本复制一份独立介质，把带版本和 UUID 的清单、驱动二进制及 Info.plist 存入 OC4VM/DriverTests。回到 Windows 端后重新读取 HFS+，核对三个新增文件和全部原文件才输出对应的 VMDK 描述。两轮共四次均通过。每份副本的 683 个 EFI 文件保持原样，清单中 boot_enabled 为 false。副本没有加入运行中虚拟机的快照链，也不会从引导阶段加载样本。

| 轮次 | 样本 | 客体封包耗时 | 含该副本传回和回读 |
|---|---|---:|---:|
| 1 | code-only 1.0.0 | 10.710 秒 | 14.980 秒 |
| 1 | version-only 1.0.1 | 0.277 秒 | 4.526 秒 |
| 2 | version-only 1.0.1 | 0.275 秒 | 4.818 秒 |
| 2 | code-only 1.0.0 | 0.286 秒 | 4.323 秒 |

第一轮从准备母版至两份副本验证结束耗时 25.115 秒，反序复测耗时 14.572 秒。首次长耗时的原因未确定。测试不包括编译、关机、切换磁盘、重启、用户审批或实际加载。不能由封包耗时推断驱动更新的总体时长或审批结果。日常的图形队列与渲染逻辑优先在用户态迭代，单独记录确需变更内核接口的测试。

[第一轮原始数据](../../../evidence/2026-12-13/kext-probe/media-forward.json) · [反序复测](../../../evidence/2026-12-13/kext-probe/media-reverse.json)

## 从只读封包复装和更新

测试机在北京时间 15:31 经原来的 OC4VM 启动，用户批准的第二份 1.0.0 已列入辅助内核集合（AuxKC）。该模块没有设备匹配项，重启后最初未在运行。常规加载返回 0，运行中 UUID 为 D4C9F83F-0053-306D-A081-2FF5D5D4F53E，内核同时记录了 revision 2 start 和 ready。[批准后首次启动记录](../../../evidence/2026-12-13/kext-probe/approved-code-only.json)

本次使用反序封包的两个镜像作为只读安装介质。每次都先确认上一版已停止并从加载列表消失，再从镜像复制文件到 /Library/Extensions，核对 SHA-256 和 UUID 后通过系统常规接口请求加载。两次之间未重启，均使用管理员权限，没有修改系统审批策略。

| 安装内容 | 加载结果 | 交叉验证 |
|---|---|---|
| 同一份已批准的 1.0.0 | 返回 0，无需再次批准 | 记录了 stop、start、ready，运行中和 AuxKC 的 UUID 均为 D4C9F83F 开头 |
| 1.0.1，仅改版本数据 | 返回 27，要求在系统设置中批准 | 磁盘 UUID 以 E012970E 开头，AuxKC 仍为 D4C9F83F，运行中没有 JKLoadProbe |

1.0.1 与 1.0.0 的指令段相同，整个二进制和 plist 的哈希均不同。日志中有 approvedUnbuiltExtensions 字样，随后明确记录重建失败及错误 27。本次没有观察到系统设置的具体对话框，不能据此判断再次认证的形式。加载失败后两份临时介质均已卸载。

当前引导配置中启用的 5 个原配扩展均能在已加载列表匹配对应的 UUID。JKLoadProbe 仅在封包的数据目录里，未参与本次引导。这里验证的是常规安装后能否复用已有批准，无法回答 OpenCore 在引导阶段载入自研驱动时是否存在首次或更新审批。

[两次复装及系统响应](../../../evidence/2026-12-13/kext-probe/mounted-reinstall.json) · [更新后复核及原配扩展匹配](../../../evidence/2026-12-13/kext-probe/mounted-result.json)

## CUA 重新批准实测

2026 年 12 月 13 日，在 VMware-vGPU-Tahoe26 上重建已批准的 1.0.1，核对原版二进制和属性表摘要一致后，用 `variants.py` 的 `approval_probe()` 只加一行启动日志。版本仍是 1.0.1，包标识仍是 `local.jk.JKLoadProbe`，属性表 SHA-256 保持不变。

| 检查阶段 | 磁盘 UUID 前缀 | 辅助内核集合 | 正在运行 |
|---|---|---|---|
| 安装前 | E012970E | E012970E | 未加载 |
| 首次请求加载，返回 27 | 179142B2 | E012970E | 未加载 |
| CUA 完成批准和图形认证后 | 179142B2 | 179142B2 | 未加载 |
| 系统正常重启后 | 179142B2 | 179142B2 | 未加载 |
| 再次请求加载，返回 0 | 179142B2 | 179142B2 | 179142B2 |

本次在 VMware 窗口中使用 CUA Driver 0.73.7 对标明 `Unidentified - JKLoadProbe` 的更新执行“允许”，在管理员密码框中逐键输入并点击“修改设置”。确认辅助内核集合更新后，在同一设置页选择“重新启动”。自动登录后再次运行加载命令，内核日志出现 `JKLoadProbe CUA approval check 20261213`。四个图形驱动保持原版本。此次结果仅覆盖该测试机、已登录桌面和这一份探针更新。

安装和状态核验经 SSH 完成。驱动脚本的普通管理命令优先执行 `sudo -n`。若明确返回需要密码且没有命令输出，再使用已有的 SSH 会话向 `sudo -S` 提供认证，无需在桌面逐键输入。没有修改 sudoers。对当前已安装的加日志版本，可使用 `scripts/tahoe_driver.py` 的 `--driver probe-log status` 核对。

[构建摘要、加载状态和内核日志](../../../evidence/2026-12-13/kext-probe/cua-approval.json)

## 只读核验

```sh
/usr/bin/csrutil status
/usr/bin/shasum -a 256 /Library/Extensions/JKLoadProbe.kext/Contents/{MacOS/JKLoadProbe,Info.plist}
/usr/bin/kmutil showloaded --list-only | /usr/bin/grep -F local.jk.JKLoadProbe
```

用相同的包和系统版本比较两组结果。分别记录 sudo 认证、扩展审批提示、是否需要重启和启动后加载状态。只有已加载列表中出现目标扩展，才能认定加载成功。
