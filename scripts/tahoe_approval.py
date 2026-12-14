"""在专用 Tahoe 的已登录桌面上完成本项目 kext 的系统批准。"""

import re
import time
from contextlib import closing

from prepare_tahoe import check
from tahoe_cua import Desktop
from tahoe_metal import console_ready

SETTINGS = "系统设置"
PRIVACY = "隐私与安全性"
RESTART = "需要重新启动才能使用新的系统扩展"
PANEL = "x-apple.systempreferences:com.apple.preference.security?Privacy"


def pending(request, obs, bundle, target):
    return (
        request
        and request.get("state") == "awaiting_approval"
        and request.get("code") == 27
        and request.get("boot") == obs["boot"]
        and request.get("target") == obs["disk"] == target["uuid"]
        and obs["package"] == target
        and not obs["loaded"]
        and re.fullmatch(
            rf"Extension with identifiers {re.escape(bundle)} not approved to load\."
            r" Please approve using System Settings\.",
            request.get("detail", "").strip(),
        )
        is not None
    )


def token(view, role):
    rows = re.findall(rf"(?m)^\s*-\s*\[(\d+)\] {role}(?= \[|$)", view["tree_markdown"])
    check(len(rows) == 1, "系统授权控件不唯一或已变化")
    return view["snapshot_id"] + ":" + rows[0]


def sheet_tokens(view, user):
    tree = view["tree_markdown"]
    check(
        "AXSheet " in tree
        and "“隐私与安全性”正在尝试修改你的系统设置。" in tree
        and "输入密码允许此操作。" in tree
        and len(re.findall(r"\] AXTextField\b", tree)) == 2,
        "不是本次系统设置授权表单",
    )
    token(view, rf'AXTextField = "{re.escape(user)}"')
    return token(view, r'AXTextField "密码" = "密码"'), token(view, r'AXButton "修改设置"')


def check_prompt(tree, name):
    developers = re.findall(r"来自开发者“([^”]+)”的系统软件已经更新。", tree)
    check(
        developers == ["Unidentified - " + name] and tree.count("系统软件") == 1,
        "未唯一匹配本次驱动更新，保留系统设置现场",
    )


def wait_for(test, deadline, message):
    while time.monotonic() < deadline:
        result = test()
        if result:
            return result
        time.sleep(0.6)
    raise ValueError(message)


def ready_desktop(guest, user):
    try:
        console_ready(guest.ssh)
    except ValueError:
        return None
    check(guest.read("/usr/bin/stat", "-f", "%Su", "/dev/console") == user, "控制台账号不一致")
    ui = Desktop(guest.ssh)
    try:
        ui.initialize()
    except ValueError as exc:
        ui.close()
        if str(exc).startswith("远端 CUA 退出"):
            return None
        raise
    except Exception:
        ui.close()
        raise
    return ui


class Approval:
    def __init__(self, ui, guest, user, name, deadline):
        self.ui = ui
        self.guest = guest
        self.user = user
        self.name = name
        self.deadline = min(time.monotonic() + 90, deadline)

    def windows(self, app):
        return [
            (x["pid"], x["window_id"], x["title"])
            for x in self.ui.call("list_windows")["windows"]
            if x["app_name"] == app
        ]

    def view(self, window, query=None):
        pid, wid, _ = window
        kwargs = {"query": query} if query else {}
        v = self.ui.call("get_window_state", pid=pid, window_id=wid, max_elements=250, **kwargs)
        check((v["pid"], v["window_id"]) == (pid, wid), "窗口归属已变化")
        return v

    def run(self, view, button, field=None):
        steps = [{"tool": "click", "args": {"element_token": button}}]
        if field:
            steps.insert(
                0,
                {"tool": "set_value", "args": {"element_token": field, "value": self.guest.login}},
            )
        try:
            reply = self.ui.call(
                "run_steps", pid=view["pid"], window_id=view["window_id"], steps=steps, observe={}
            )
        except Exception:
            if field:
                raise RuntimeError("系统授权未收到确认，不重放密码操作") from None
            raise
        check(reply.get("executed") == len(steps), "系统设置未完成预定操作")

    def panel(self):
        found = [x for x in self.windows(SETTINGS) if x[2] == PRIVACY]
        check(len(found) <= 1, "存在多个隐私与安全性窗口")
        return found[0] if found else None

    def open_panel(self):
        for w in self.windows("UserNotificationCenter"):
            n = self.view(w)
            if f"由“Unidentified - {self.name}”签名的系统扩展" in n["tree_markdown"]:
                self.run(n, token(n, 'AXButton "打开系统设置"'))
                break
        else:
            if not self.panel():
                self.guest.read("/usr/bin/open", PANEL)
        panel = wait_for(self.panel, self.deadline, "隐私与安全性页面未打开")
        return panel

    def check_panel(self, panel):
        check(self.panel() == panel, "系统设置窗口已变化")
        path = self.guest.read("/bin/ps", "-p", str(panel[0]), "-o", "comm=")
        check(
            path == "/System/Applications/System Settings.app/Contents/MacOS/System Settings",
            "授权窗口不属于系统设置",
        )
        check(
            self.guest.read("/usr/bin/stat", "-f", "%Su", "/dev/console") == self.user,
            "控制台账号不一致",
        )
        console_ready(self.guest.ssh)

    def request(self, panel, mark, *, matched=False):
        def prompt():
            tree = self.view(panel, "系统软件")["tree_markdown"]
            return tree if "系统软件" in tree else None

        check_prompt(wait_for(prompt, self.deadline, "没有本次批准通知"), self.name)
        self.check_panel(panel)
        if not matched:
            old = self.windows(SETTINGS)
            check(not any(p == panel[0] and not t for p, _, t in old), "系统设置已有待处理的表单")
            view = self.view(panel, "允许")
            button = token(view, r"AXButton \(允许\)")
            mark("matched", pid=panel[0], window=panel[1], cua=self.ui.info["version"])
            self.run(view, button)

        def sheet():
            candidates = [w for w in self.windows(SETTINGS) if w[0] == panel[0] and not w[2]]
            # 系统设置在过渡动画中会短暂列出多个无标题窗口。
            if len(candidates) == 1:
                v = self.view(candidates[0])
                if "AXSheet " in v["tree_markdown"] and "修改设置" in v["tree_markdown"]:
                    return v

        view = wait_for(sheet, self.deadline, "未找到同一系统设置进程的新授权表单")
        field, button = sheet_tokens(view, self.user)
        mark("confirming", sheet=view["window_id"])
        self.run(view, button, field)
        mark("confirmed")

    def restart(self, panel, observe, mark):
        def action():
            v = self.view(panel, "重新启动")
            if RESTART in v["tree_markdown"] and "AXButton (重新启动)" in v["tree_markdown"]:
                return v

        wait_for(action, self.deadline, "未出现更新扩展后的重启提示")
        after = wait_for(observe, self.deadline, "辅助内核集合尚未更新")
        self.check_panel(panel)
        view = action()
        check(view is not None, "重启提示已改变")
        button = token(view, r"AXButton \(重新启动\)")
        mark("restarting", before_restart=after)
        self.run(view, button)


def approve(guest, sftp, user, name, bundle, target, request, obs, deadline, save):
    check(pending(request, obs, bundle, target), "未匹配同一启动会话中的批准请求")
    progress = request.setdefault("approval", {})
    stage = progress.get("stage")
    if stage == "restarting":
        return
    check(guest.login, "缺少本次交互认证")

    def mark(step, **details):
        progress.update(stage=step, **details)
        save()
        print("CUA", name, step, flush=True)

    def observe():
        after = guest.observe(sftp, name, bundle, target)
        check(pending(request, after, bundle, target), "重启前候选或会话变化")
        return after if after["aux"] == after["disk"] else None

    desktop = wait_for(
        lambda: ready_desktop(guest, user),
        min(deadline, time.monotonic() + 240),
        "SSH 已连接，尚未等到已登录桌面和客体 CUA",
    )
    with closing(desktop) as ui:
        page = Approval(ui, guest, user, name, deadline)
        panel = page.open_panel()
        if stage in ("matched", "confirming", "confirmed"):
            check((progress["pid"], progress["window"]) == panel[:2], "原批准页面已关闭")
        if stage not in ("confirming", "confirmed"):
            check(obs["aux"] != target["uuid"], "缺少同一会话的系统批准记录")
            page.request(panel, mark, matched=stage == "matched")
        page.restart(panel, observe, mark)
