# Tahoe 虚拟机的 CUA 入口

在仓库根目录的 PowerShell 中运行。目标由 `tahoe_runtime.VM` 限定到 VMware-vGPU-Tahoe26。驱动位于客体 `/Applications/CuaDriver.app`，用户的登录终端也可以直接运行 `cua-driver`。SSH 入口使用绝对路径，既不依赖 shell 搜索路径，也不需要向局域网开放 CUA 端口。

## 单次查询

```powershell
$python = ".\artifacts\ssh-env\Scripts\python.exe"
& $python -X utf8 scripts/tahoe_cua.py --check
& $python -X utf8 scripts/tahoe_cua.py --call list_windows --args '{"app":"Calculator"}'
```

在当前主机上，用户名和已核验的 SSH 公钥指纹放在 Git 忽略的 `artifacts/cua-guest/connection.json` 中。换工作目录时可显式传入 `--user` 和 `--host-key`。只在认证提示中输入本地账号密码。不要把密码放进 JSON、命令行或仓库。每次启动脚本会用 vmrun 查询当前 IP，连接时核对主机公钥，随后检查桌面账号。

## 连续操作

```powershell
& $python -X utf8 -u scripts/tahoe_cua.py
```

同一进程内逐行输入 JSON，只建立一次 SSH 和 MCP 连接。示例第一行查窗口，第二行定向读控件。实际操作时请将示例中的 PID 和窗口号换为当次查询结果。

```jsonl
{"tool":"list_windows","args":{"app":"Calculator"}}
{"tool":"get_window_state","args":{"pid":1255,"window_id":90,"query":"全部清除"}}
```

使用刚返回的 `snapshot_id` 和行号组成 `element_token`。已知的一组操作交给 `run_steps`，检查返回的变更是否符合预期。界面重排后使用最新快照重新定位。输入 `exit` 结束会话。Python 测试可以通过 `with tahoe_cua.connect() as ui` 和 `ui.call(...)` 复用同一连接。

窗口读取和批量操作后的观察默认设置 `include_screenshot=false`，观察默认请求 `since="latest"`。本入口以结构化文本为主，图形、像素颜色和未暴露元素的画布仍需单独核对。在登录后的桌面执行，避免在锁屏状态下把图形结果当作验收证据。

[本次测试结果](../evidence/2026-12-14/cua/verified.json) · [CUA 官方虚拟机与 SSH 使用说明](https://cua.ai/docs/cua-driver/guides/vms-and-remote)

## 已授权测试机上更新 JKVgpuCatalog 的实测

现在用同一个发布命令完成编译、安装、批准、重启和加载核对。无须单独运行 CUA 会话。已用客体 CUA 0.73.7 在 Tahoe 26.7.3 上对 JKVgpuCatalog 完成[中途恢复](../evidence/2026-12-14/cua-release/README.md)和[单次发布](../evidence/2026-12-14/cua-deploy/deploy.json)两种实机验收。其他驱动的首次安装提示尚未验证。

```powershell
$cfg = Get-Content -Raw -LiteralPath '.\artifacts\cua-guest\connection.json' | ConvertFrom-Json
& ".\artifacts\ssh-env\Scripts\python.exe" -X utf8 -u scripts/tahoe_driver.py --user $cfg.user --host-key $cfg.host_key --driver catalog deploy
```

`deploy` 和 `resume` 默认等候 600 秒。需要保留系统批准现场时指定 `--manual-approval`，也可以用 `--wait 0` 只发出请求。已知请求在重启时中断可把最后的 `deploy` 换为 `resume`。`build` 和 `status` 均不会启动 CUA。

自动流程只处理已通过 SSH 主机公钥校验的 Tahoe 及项目内当前构建。脚本要求同一次启动的 kmutil 返回 27、精确的包名和匹配的安装清单。在简体中文桌面上检查通知和更新条目，按系统设置的进程、窗口、当前账号和新出现的表单定位，重启前再次检查磁盘和辅助内核集合。账号认证复用当次终端输入。进度文件只保留流程阶段、窗口编号和驱动核对结果。脚本在发送表单和重启前写入进度，恢复时不会自动重发这两项。若页面、账号或版本不一致，保留现场，先检查 `artifacts/tahoe-driver/<时间>/progress.json`。旧实验中逐步点按的方法保留在下文。

在已运行过主屏服务的启动会话里，即使目录节点和客户端都已释放，旧版仍可能被系统持有。仅当卸载返回 71 和对应的 libkern 错误、已知旧包三处 UUID 一致、桌面账号正确、服务和插件均已清理时，自动执行一次准备重启。若再次无法卸载，保留旧文件。正常流程可能共重启两次。SSH 往往先于图形桌面恢复，脚本等候登录、解锁和 CUA 初始化后再操作界面。

在 Tahoe 上同时出现的“隐私与安全性”面板和“系统设置”窗口有不同的 PID。系统设置的密码框和确认按钮位于同进程新出现的 AXSheet，过渡动画期间可能存在多个无标题窗口。等待唯一表单后再读取，用新的元素令牌提交两步操作。点重启前需确认目标 UUID 的磁盘包和 AuxKC 均已更新，重启后再核对实际加载的包。

1.7.0 第一次授权重启曾停在苹果标志约一半处，[VMX 时间线与故障盘记录](../evidence/2026-12-14/ioaccel-surface/driver/stall.json)保留了固件交接、Tools 心跳超时和强制断电的过程。VMware 控制台用于定位启动故障，VIX 仍用于实际桌面像素验收。冷启动后使用原有部署请求的 resume，未重复安装。随后数次热重启正常，不能据此推断最初的停滞原因。

1.3.0 升至 1.4.0 前创建了[第十二个冷快照](../evidence/2026-12-14/pci-display/driver/snapshots.txt)。客体 CUA 确认 UserNotificationCenter 提示中的驱动名后点“打开系统设置”，核对隐私页的开发者名，再单独查“允许”。密码表单属于系统设置新出现的 AXSheet。按“修改设置”后短暂出现的窗口会消失，应重新列出窗口并从隐私页获取“重新启动”的按钮。确认[磁盘和 AuxKC 一致](../evidence/2026-12-14/pci-display/driver/allow.json)后点击重启。`tahoe_driver.py --driver catalog deploy --wait 210` 在这轮自动跨过连接中断，[完成重启核验](../evidence/2026-12-14/pci-display/driver/deploy.json)，无需另跑 resume。

2026-12-14 在 Tahoe 26.7.3 上用客体 Cua Driver 0.73.7 的持续 MCP 连接完成目录驱动从 1.0.0 到 1.1.0 的正常系统批准和重启。操作前有[冷快照和旧驱动核对](../evidence/2026-12-14/display-link/cold.json)。[部署记录](../evidence/2026-12-14/display-link/deploy.json)中 kmutil 返回 27，系统设置和通知中心都指出更新来自 `Unidentified - JKVgpuCatalog`。

1. 核对桌面账号，打开“隐私与安全性”，按“系统软件”和“允许”查询。确认提示与本次更新对应后，用当前快照的按钮执行 AXPress。不要把应用来源下拉菜单当成批准按钮。
2. 单独定位系统设置的授权表单，核对账号、密码框以及“修改设置”。本次 `type_text` 报告投递 0 个字符。重新读取表单后，用 `run_steps` 在密码框执行 `set_value` 并按“修改设置”。登录值仅取自当次交互认证，不写入命令行、文件或操作回显。
3. 表单消失后，页面提示需要重新启动。[批准后的实测](../evidence/2026-12-14/display-link/after-allow.json)显示磁盘与 AuxKC 已更新，内核尚未加载。按该页面的“重新启动”后 SSH 断开。SSH 比桌面更早恢复，需另查已登录且未锁屏。
4. [重启验收](../evidence/2026-12-14/display-link/resumed.json)确认启动会话改变，磁盘包、AuxKC 与当前加载的 UUID 均为 `80F2BFA2-E556-374B-BFE3-52E50B024D6E`。再用独立枚举和绘图程序核对主屏路由与释放。本次不需要在 Windows 控制台操作。其他驱动或系统版本仍要以实际提示和结果为准。

1.2.0 升至 1.3.0 时重复实测了这一流程。在[第十一个冷快照](../evidence/2026-12-14/display-pipe/driver/snapshots.txt)后，从通知确认项目名称，在隐私与安全性页面点“允许”。在同一表单中用两步完成 `set_value` 和“修改设置”。此时 [AuxKC 已更新但尚未加载](../evidence/2026-12-14/display-pipe/driver/allow.json)。点击“重新启动”后，[部署轮询](../evidence/2026-12-14/display-pipe/driver/deploy.json)在 SSH 中断时超时。恢复 SSH 后用 `tahoe_driver.py --driver catalog resume` 延续原请求，[重启后的核对](../evidence/2026-12-14/display-pipe/driver/resume.json)确认 UUID 为 `99DE37C1-0677-3DD9-9B13-26509C41E4CE`。本次没有重复安装。随后在干净源码上完成[两路 GPU 及显示测量](../evidence/2026-12-14/display-pipe/observed.json)。
