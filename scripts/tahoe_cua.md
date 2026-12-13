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
