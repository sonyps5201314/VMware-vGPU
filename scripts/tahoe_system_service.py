"""在已授权的 Tahoe 实验机上前台运行系统 Metal 服务。退出时撤销设备并清理临时插件。"""

import argparse
import getpass
import msvcrt
import signal
import subprocess
import sys
import threading
import time
from contextlib import nullcontext
from datetime import datetime

from client_test import HOST
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import (
    aqua,
    backend,
    build_probes,
    display_link,
    exposed,
    publication,
)
from tahoe_driver import Guest, driver_config, exclusive, staging, write
from tahoe_launchd import activation, verify_process
from tahoe_metal import console_ready, counters
from tahoe_multiplex import owners
from tahoe_probe import preflight
from tahoe_ssh import guest_info, session
from tahoe_system_metal import installed, prepare


def serve(g, s, cfg, folder, source, seconds=0, slots=4, transport="auto", *, pci=False):
    name, bundle, _, target = driver_config("catalog")[:4]
    driver = g.observe(s, name, bundle, target)
    check(
        driver["loaded"] == driver["aux"] == target["uuid"]
        and driver["package"] == target
        and not exposed(g)
        and not owners(g.ssh),
        "目录驱动、发布节点或窗口状态不符",
    )
    node = g.registry("JKVgpuMetal")
    ws = ["/usr/bin/pgrep", "-x", "WindowServer"]
    info = {
        "boot": g.boot(),
        "guest": guest_info(g.ssh),
        "driver": driver,
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT),
        "host_binary_sha256": digest(HOST),
        "vmx": cfg["vmx_pids"],
        "backend": node,
        "console": console_ready(g.ssh),
        "window_server": g.read(*ws),
        "duration_limit": seconds,
        "pci": pci,
    }
    stop = threading.Event()
    old = signal.signal(signal.SIGINT, lambda *_: stop.set())
    try:
        with staging(g.ssh, s) as root:
            prepare(g, s, root, source, info, service=True, folder=folder)
            support = "_launch_activate_socket" in g.read(
                "/usr/bin/xcrun", "nm", "-u", root + "/gpu-provider"
            )
            if transport == "auto":
                transport = "launchd" if support or source is None else "private"
            check(
                transport in ("private", "launchd") and (transport == "private" or support),
                "指定构建不支持系统服务，请省略 --build 重编",
            )
            info["transport"] = transport
            tools = root + "/probes"
            s.mkdir(tools, 0o700)
            info["tools"] = build_probes(g, s, tools, folder)
            info["initial"] = aqua(g, s, tools, "before")
            check(
                not info["initial"]["devices"] and not info["initial"]["default"],
                "已存在其他 Metal 设备，未发布",
            )
            check(not stop.is_set(), "已取消启动")
            with (
                activation(g, s, root, cfg, node, info, slots)
                if transport == "launchd"
                else nullcontext() as control,
                installed(g, s, root, info),
                backend(
                    g, cfg, root, node, folder, info, slots=slots, foreground=True, control=control
                ) as monitor,
                publication(
                    g, root, "serve-pci" if pci else "serve-display", info, observe=True
                ) as (entry, renew, access),
            ):
                if control:
                    verify_process(g, info)
                start = time.monotonic()
                info["active"] = aqua(g, s, tools, "online")
                info["route"] = display_link(info["active"], entry)
                access("after_enumeration")
                check(
                    info["active"]["default"].get("id") == entry
                    and [d["id"] for d in info["active"]["devices"]] == [entry],
                    "系统默认设备未切换为本次发布的设备",
                )
                (primary,) = [d for d in info["active"]["displays"] if d["main"]]
                info["main_device"] = primary["gpu"].get("id", 0)
                print(
                    f"应用默认 Metal 设备 {entry}，主屏 Metal 设备 {info['main_device'] or '未关联'}，可用队列 {slots}，接入方式 {transport}。按 Q 停止。",
                    flush=True,
                )
                count = 0
                next_check = start
                reason = "interrupt"
                while not stop.is_set():
                    now = time.monotonic()
                    if sys.stdin.isatty() and msvcrt.kbhit() and msvcrt.getwch() in ("q", "Q"):
                        reason = "keyboard"
                        break
                    if seconds and now - start >= seconds:
                        reason = "limit"
                        break
                    monitor()
                    if now >= next_check:
                        renew()
                        check(g.read(*ws) == info["window_server"], "图形会话已变化，正在撤销设备")
                        count += 1
                        info.update(renewals=count, active_seconds=round(now - start, 3))
                        write(folder / "progress.json", info)
                        next_check = now + 3
                    stop.wait(0.12)
                info.update(
                    reason=reason,
                    active_seconds=round(time.monotonic() - start, 3),
                )
                print("撤销发布，等待已连接应用退出", flush=True)
            info["final"] = aqua(g, s, tools, "after")
        info.update(
            boot_after=g.boot(),
            ws_after=g.read(*ws),
            nodes=exposed(g),
            clients=owners(g.ssh),
            closed=counters(folder / "provider.log", "MUX_CLOSED"),
        )
        check(
            info["withdrawn"]
            and info["removed"]
            and (transport == "private" or info["launchd"]["removed"])
            and info["closed"]["released"] == 1
            and info["closed"]["guards"] == 1
            and not info["nodes"]
            and not info["clients"]
            and info["boot_after"] == info["boot"]
            and info["ws_after"] == info["window_server"]
            and all(
                info["initial"][k] == info["final"][k]
                for k in ("devices", "default", "framebuffers", "displays")
            )
            and digest(HOST) == info["host_binary_sha256"]
            and preflight(require_media=False) == cfg,
            "停服后的系统设备、主屏路由或会话未恢复",
        )
        write(folder / "stopped.json", info)
        print("系统 Metal 服务已停止", info["stop"], flush=True)
    finally:
        signal.signal(signal.SIGINT, old)
        write(folder / "progress.json", info)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument("--build", help="复用 artifacts 下已验证的主屏构建，默认从源码构建")
    parser.add_argument("--slots", type=int, choices=range(1, 5), default=4)
    parser.add_argument(
        "--transport",
        choices=("auto", "launchd", "private"),
        default="auto",
        help="新构建默认由 launchd 管理接入，旧构建使用原账号的私人端点",
    )
    parser.add_argument("--seconds", type=int, default=0, help="运行秒数，默认等待 Q 或 Ctrl+C")
    parser.add_argument("--pci", action="store_true", help="将发布节点挂接到 VMware 显示控制器")
    args = parser.parse_args()
    check(args.seconds >= 0, "时长不能为负数")
    source = (CACHE / args.build).resolve() if args.build else None
    if source is not None:
        check(source.parent == CACHE.resolve() and source.is_dir(), "构建目录错误")
    cfg = preflight(require_media=False)
    folder = CACHE / datetime.now().strftime("system-service-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    login = getpass.getpass("Tahoe local account: ")
    with (
        exclusive(),
        session(cfg, args.user, args.host_key, login=login) as ssh,
        ssh.open_sftp() as s,
    ):
        serve(
            Guest(ssh, login),
            s,
            cfg,
            folder,
            source,
            args.seconds,
            args.slots,
            args.transport,
            pci=args.pci,
        )
