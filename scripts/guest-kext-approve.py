"""Approve a pending third-party kext in System Settings with the guest's cua-driver CLI.

Run on the guest:  ssh -F artifacts/tahoe-ssh/config tahoe 'P=<password> /usr/local/bin/python3 -I - <Name>' < scripts/guest-kext-approve.py
<Name> is what follows "Unidentified - " in the prompt (e.g. VoodooHDA). The password is read from the
environment variable P only and never printed. Stops at "需要重新启动"; the caller reboots.

How Tahoe lays it out (codex notes, scripts/tahoe_cua.md before ef89006, re-verified 2026-12-25 on cua-driver 0.85.0):
- the alert "系统扩展已更新" belongs to UserNotificationCenter;
- the "允许" button is in System Settings' "隐私与安全性" window, next to the text
  "来自开发者“Unidentified - <Name>”的系统软件已经更新。";
- the password form is an AXSheet in a new untitled window of the same System Settings process;
  type_text delivers nothing into its secure field, set_value works (in one run_steps with the click).
"""

import json
import os
import subprocess
import sys
import time

CUA = os.path.expanduser("~/.local/bin/cua-driver")
SETTINGS = "系统设置"
PANEL_TITLE = "隐私与安全性"
PANEL_URL = "x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension"


def call(tool, args):
    r = subprocess.run([CUA, "call", tool, json.dumps(args, ensure_ascii=False)],
                       capture_output=True, text=True, timeout=90)
    try:
        return json.loads(r.stdout)
    except ValueError:
        return {"raw": r.stdout[:400], "stderr": r.stderr[:400]}


def say(*a):
    print(*a, flush=True)


def daemon_running():
    r = subprocess.run([CUA, "status"], capture_output=True, text=True)
    return "daemon is running" in (r.stdout + r.stderr)


def ensure_daemon():
    # `call` does not start the daemon; after a reboot nothing runs until someone opens the app.
    if daemon_running():
        return
    subprocess.run(["open", "-g", "-a", "/Applications/CuaDriver.app", "--args", "serve"])
    for _ in range(30):
        time.sleep(0.5)
        if daemon_running():
            say("started the cua-driver daemon")
            return
    sys.exit("cua-driver daemon did not start")


def windows(app):
    return [w for w in call("list_windows", {}).get("windows", []) if w.get("app_name") == app]


def tree(w, query=None):
    args = {"pid": w["pid"], "window_id": w["window_id"], "include_screenshot": False}
    if query:
        args["query"] = query
    return call("get_window_state", args).get("tree_markdown", "")


def wait(test, seconds, what):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        got = test()
        if got:
            return got
        time.sleep(0.7)
    sys.exit("timed out waiting for " + what)


def steps(w, steps_):
    r = call("run_steps", {"pid": w["pid"], "window_id": w["window_id"], "steps": steps_, "delay_ms": 300})
    if not r.get("ok") or r.get("executed") != len(steps_):
        sys.exit("run_steps failed: " + json.dumps({k: r.get(k) for k in ("ok", "executed", "failed_step")},
                                                   ensure_ascii=False))


def main():
    name = sys.argv[1]
    password = os.environ.get("P")
    if not password:
        sys.exit("P is not set")
    ensure_daemon()

    for w in windows("UserNotificationCenter"):
        if f"Unidentified - {name}" in tree(w):
            steps(w, [{"click": {"role": "AXButton", "name": "好"}}])
            say("dismissed the alert")

    def panel():
        found = [w for w in windows(SETTINGS) if w.get("title") == PANEL_TITLE]
        return found[0] if len(found) == 1 else None

    if not panel():
        subprocess.run(["open", PANEL_URL])
    p = wait(panel, 30, "the 隐私与安全性 window")
    mark = f"来自开发者“Unidentified - {name}”的系统软件"
    wait(lambda: mark in tree(p, "系统软件|允许"), 30, "the prompt for " + name)
    say("prompt matched:", mark)

    before = {w["window_id"] for w in windows(SETTINGS)}
    steps(p, [{"click": {"role": "AXButton", "name": "允许"}}])
    say("pressed 允许")

    def sheet():
        for w in windows(SETTINGS):
            if w["pid"] == p["pid"] and not w.get("title") and w["window_id"] not in before:
                t = tree(w)
                if "AXSheet" in t and "修改设置" in t and "正在尝试修改你的系统设置" in t:
                    return w
        return None

    s = wait(sheet, 30, "the password sheet")
    steps(s, [{"set_value": {"role": "AXTextField", "name": "密码", "value": password}},
              {"click": {"role": "AXButton", "name": "修改设置"}}])
    say("submitted the sheet")

    wait(lambda: "需要重新启动" in tree(p, "重新启动"), 60, "需要重新启动")
    say("approved: 需要重新启动才能使用新的系统扩展")


if __name__ == "__main__":
    main()
