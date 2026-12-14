"""通过 SSH 操作 Tahoe 桌面。单次查询走 CLI，连续操作复用 MCP 连接，每行一条 JSON。"""

import argparse
import ipaddress
import json
import re
import subprocess
import sys
from contextlib import contextmanager

from prepare_tahoe import ROOT, check
from tahoe_runtime import VM, VMRUN
from tahoe_ssh import command, session

CONFIG = ROOT / "artifacts/cua-guest/connection.json"
DRIVER = "/Applications/CuaDriver.app/Contents/MacOS/cua-driver"


def target():
    peer = subprocess.check_output(
        [str(VMRUN), "-T", "ws", "getGuestIPAddress", str(VM / "macos.vmx")],
        timeout=30,
        text=True,
    ).strip()
    ip = ipaddress.IPv4Address(peer)
    check(
        ip.is_private and not ip.is_loopback and not ip.is_link_local and not ip.is_unspecified,
        "测试机地址异常",
    )
    return {"peer": peer}


def options(name, args):
    result = dict(args)
    if name == "get_window_state":
        result.setdefault("include_screenshot", False)
        result.setdefault("max_elements", 100)
    elif name == "run_steps":
        observe = dict(result.get("observe") or {})
        observe.setdefault("include_screenshot", False)
        observe.setdefault("since", "latest")
        observe.setdefault("max_elements", 100)
        result["observe"] = observe
        result.setdefault("delivery_mode", "background")
    return result


class Desktop:
    def __init__(self, ssh):
        self.src, self.out, self.err = ssh.exec_command(DRIVER + " mcp", timeout=45)
        self.sequence = 0
        self.images = 0

    def rpc(self, method, params, notify=False):
        self.sequence += 1
        request = {"jsonrpc": "2.0", "method": method, "params": params}
        if not notify:
            request["id"] = self.sequence
        self.src.write(json.dumps(request) + "\n")
        self.src.flush()
        if notify:
            return None
        while True:
            raw = self.out.readline()
            check(raw, "远端 CUA 退出，请核对已登录桌面和应用权限")
            reply = json.loads(raw)
            if "id" not in reply:
                continue
            check(reply["id"] == self.sequence, "MCP 应答编号不匹配")
            if "error" in reply:
                raise RuntimeError(str(reply["error"])[:500])
            return reply["result"]

    def initialize(self):
        result = self.rpc(
            "initialize",
            {
                "protocolVersion": "2025-06-18",
                "capabilities": {},
                "clientInfo": {"name": "tahoe-cua", "version": "1.0"},
            },
        )
        self.info = result["serverInfo"]
        check(self.info["name"] == "cua-driver", "远端未返回 CUA 驱动身份")
        self.rpc("notifications/initialized", {}, notify=True)

    def call(self, name, **args):
        reply = self.rpc("tools/call", {"name": name, "arguments": options(name, args)})
        content = reply.get("content", [])
        self.images += sum(block["type"] == "image" for block in content)
        if reply.get("isError"):
            message = next((x["text"] for x in content if x["type"] == "text"), "CUA 请求失败")
            raise RuntimeError(message[:650])
        if "structuredContent" in reply:
            return reply["structuredContent"]
        return {"text": "\n".join(x["text"] for x in content if x["type"] == "text")}

    def close(self):
        self.src.close()
        self.out.channel.close()


def connection(user=None, host_key=None):
    settings = (
        json.loads(CONFIG.read_bytes()) if not (user and host_key) and CONFIG.exists() else {}
    )
    check(isinstance(settings, dict), "Tahoe 连接配置格式有误")
    user = user or settings.get("user")
    host_key = host_key or settings.get("host_key")
    check(
        isinstance(user, str)
        and user.strip()
        and isinstance(host_key, str)
        and re.fullmatch(r"SHA256:[A-Za-z0-9+/]{43}", host_key),
        "请指定 --user 和已经核对的 --host-key",
    )
    return user, host_key


@contextmanager
def transport(user=None, host_key=None):
    user, host_key = connection(user, host_key)
    with session(target(), user, host_key) as client:
        check(
            command(client, ["/usr/bin/stat", "-f", "%Su", "/dev/console"]).decode().strip()
            == user,
            "SSH 用户不是当前桌面用户",
        )
        yield client


def call_once(client, name, args):
    check(re.fullmatch(r"[a-z][a-z0-9_]*", name), "工具名无效")
    src, out, err = client.exec_command(DRIVER + " call " + name, timeout=45)
    try:
        src.write(json.dumps(options(name, args)) + "\n")
        src.close()
        raw = out.read()
        error = err.read()
        check(out.channel.recv_exit_status() == 0, error.decode(errors="replace")[:600])
        return json.loads(raw)
    finally:
        out.channel.close()


@contextmanager
def connect(user=None, host_key=None):
    with transport(user, host_key) as client:
        desktop = Desktop(client)
        try:
            desktop.initialize()
            yield desktop
        finally:
            desktop.close()


def compact(result):
    if not isinstance(result, dict):
        return result
    if result.get("ok") and (result.get("observation") or {}).get("state"):
        return {"executed": result["executed"], "state": compact(result["observation"]["state"])}
    if "tree_markdown" in result or "tree_diff" in result:
        return {
            key: result[key]
            for key in (
                "pid",
                "window_id",
                "window_title",
                "snapshot_id",
                "truncated",
                "since_status",
                "tree_markdown",
                "tree_diff",
            )
            if key in result
        }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user")
    parser.add_argument("--host-key")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--check", action="store_true", help="检查驱动身份和权限后退出")
    modes.add_argument("--call", help="用 macOS 端的 CLI 执行单条请求")
    parser.add_argument("--args", type=json.loads, default={}, help="单次调用的 JSON 参数")
    args = parser.parse_args()
    if args.call:
        with transport(args.user, args.host_key) as client:
            print(json.dumps(compact(call_once(client, args.call, args.args)), ensure_ascii=False))
        return
    with connect(args.user, args.host_key) as ui:
        try:
            print(json.dumps(ui.info, ensure_ascii=False), flush=True)
            if args.check:
                health = ui.call("health_report")
                checks = {c["name"]: c["status"] for c in health["checks"]}
                print(json.dumps(checks, ensure_ascii=False), flush=True)
                check(
                    all(
                        checks.get(k) == "pass"
                        for k in (
                            "session_active",
                            "bundle_identity",
                            "tcc_accessibility",
                            "tcc_screen_recording",
                            "ax_capability",
                            "windowserver_connection",
                        )
                    ),
                    "驱动权限或桌面会话未就绪",
                )
                return
            for line in sys.stdin:
                if not line.strip() or line.strip() == "exit":
                    break
                try:
                    item = json.loads(line)
                    result = ui.call(item["tool"], **item.get("args", {}))
                    print(json.dumps(compact(result), ensure_ascii=False), flush=True)
                except (ValueError, KeyError, TypeError, RuntimeError) as exc:
                    print(json.dumps({"error": str(exc)[:650]}, ensure_ascii=False), flush=True)
        finally:
            ui.call("end_session")


if __name__ == "__main__":
    main()
