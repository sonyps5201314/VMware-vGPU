"""仅在 Tahoe 专用机用一次正常重启观察 VMware 主屏和项目加速器的启动顺序。"""

import argparse
import getpass
import hashlib
import itertools
import json
import plistlib
import stat
import subprocess
import time
from datetime import datetime
from pathlib import Path

from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import (
    CATALOG_HEADER,
    DEFERRED,
    MODES,
    PCI_MODES,
    SYSTEM_MODES,
    exposed,
    validate_access,
    wait_node,
)
from tahoe_driver import Guest, driver_config, exclusive, staging, write
from tahoe_launchd import CTL, PARENT, loaded, owned
from tahoe_multiplex import owners
from tahoe_probe import preflight
from tahoe_ssh import session
from tahoe_system_metal import PARENT as PLUGINS
from tahoe_system_metal import boot_files, prepare
from tahoe_system_metal import installed as install_plugin

LABEL = "local.jk.JKBootDisplay"
BASE = PARENT + "/" + LABEL
DAEMONS = "/Library/LaunchDaemons"
CONFIG = DAEMONS + "/" + LABEL + ".plist"
EXE = BASE + "/display"
LOG = BASE + "/boot.ndjson"
TARGET = "system/" + LABEL


def inspect(g):
    rc, out, err = g.execute([CTL, "print", TARGET], admin=True, allow_failure=True, timeout=10)
    check(rc in (0, 113), f"启动任务状态查询失败 {err[:120]}")
    return out if rc == 0 else ""


def check_file(g, s, path, expected):
    owned(s, path, stat.S_ISREG)
    check(
        g.read("/usr/bin/shasum", "-a", "256", path).split()[0] == expected,
        "启动检查文件已变化，保留现场",
    )


def compile_study(
    g,
    s,
    base,
    folder,
    pci=False,
    metal=False,
    pipe=False,
    surfaces=False,
    defer=None,
    boot_uid=None,
    display_output=False,
):
    sources = {}
    for src in [ROOT / "guest-metal/CatalogControl.c", CATALOG_HEADER]:
        dst = base + "/" + src.name
        s.put(str(src), dst)
        sources[src.name] = digest(src)
        check(
            g.read("/usr/bin/shasum", "-a", "256", dst).split()[0] == digest(src),
            "启动检查源码传输失败",
        )
    mode = {"stage-metal": 6, "rematch-metal": 7, "control-metal": 8}.get(
        defer, 5 if surfaces else 4 if pipe else 3 if metal else 2 if pci else 1
    )
    args = [
        "/usr/bin/xcrun",
        "clang",
        "-arch",
        "x86_64",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-DJK_BOOT_DISPLAY={mode}",
        *([f"-DJK_BOOT_OWNER={boot_uid}"] if boot_uid is not None else []),
        *(["-DJK_BOOT_OUTPUT=1"] if display_output else []),
        base + "/CatalogControl.c",
        "-framework",
        "IOKit",
        "-o",
        base + "/display",
    ]
    status, out, err = g.execute(args, allow_failure=True)
    (folder / "compile.txt").write_text(out + err, encoding="utf8")
    check(not status, f"启动检查程序编译失败 {err[:240]}")
    s.get(base + "/display", str(folder / "display"))
    return sources


def arm(
    g,
    s,
    cfg,
    folder,
    *,
    pci=False,
    metal=False,
    pipe=False,
    surfaces=False,
    preload=None,
    defer=None,
    prelogin=False,
    display_output=False,
):
    check(not display_output or defer in ("rematch-metal", "control-metal"), "显示输出需要延后发布的主屏管线")
    check(
        not prelogin or (defer == "control-metal" and not preload),
        "登录前启动需要延后启用事务的主屏控制服务",
    )
    check(
        not defer or (defer in DEFERRED and surfaces and pci and metal and not preload),
        "延后发布只支持主屏表面且不能预装插件",
    )
    check(preload is None or (pci and metal), "启动前安装插件只适用于主屏模式")
    pipe = pipe or surfaces
    check(not pipe or (pci and metal), "管线绑定需要启用 PCI 主屏模式")
    check(not metal or pci, "启动期间的 Metal 节点必须连接同一 PCI 设备")
    name, bundle, _, target, _ = driver_config("catalog")
    driver = g.observe(s, name, bundle, target)
    check(
        driver["package"] == target
        and driver["disk"] == driver["loaded"] == driver["aux"] == target["uuid"],
        "目录驱动未就绪",
    )
    check(
        not owners(g.ssh)
        and not exposed(g)
        and not loaded(g)
        and not g.read("/bin/ls", "-A", PLUGINS),
        "请先停服并核对插件状态",
    )
    for path in [PARENT, DAEMONS]:
        owned(s, path, stat.S_ISDIR)
    check(
        LABEL not in s.listdir(PARENT)
        and LABEL + ".plist" not in s.listdir(DAEMONS)
        and not inspect(g),
        "已有同名文件或启动任务",
    )
    info = {
        "boot": g.boot(),
        "vmx": cfg["vmx_pids"],
        "driver": driver,
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT),
    }
    if prelogin:
        from tahoe_prelogin import owner

        info["prelogin_owner"] = owner(g)
    if display_output:
        info["display_output"] = True
    spec = {
        "Label": LABEL,
        "ProgramArguments": [EXE],
        "RunAtLoad": True,
        "KeepAlive": False,
        "Umask": 0o077,
    }
    data = plistlib.dumps(spec)
    with staging(g.ssh, s) as base:
        info["mode"] = defer or (
            "serve-surfaces"
            if surfaces
            else "serve-pipe"
            if pipe
            else "serve-pci"
            if metal
            else "pci-display"
            if pci
            else "display"
        )
        if defer:
            info["activation_signal"] = "ready"
        if defer == "control-metal":
            info["transaction_signal"] = "transactions"
        info["sources"] = compile_study(
            g,
            s,
            base,
            folder,
            pci,
            metal,
            pipe,
            surfaces,
            defer,
            info.get("prelogin_owner", {}).get("uid"),
            display_output,
        )
        with s.open(base + "/job.plist", "wx") as f:
            f.write(data)
        g.read("/usr/bin/plutil", "-lint", base + "/job.plist")
        info.update(
            spec=spec,
            executable=digest(folder / "display"),
            config=hashlib.sha256(data).hexdigest(),
        )
        write(folder / "prepared.json", info)
        g.read("/bin/mkdir", "-m", "755", BASE, admin=True)
        installed = []
        try:
            owned(s, BASE, stat.S_ISDIR)
            for src, dst, mode, h in [
                (base + "/display", EXE, "755", info["executable"]),
                (base + "/job.plist", CONFIG, "644", info["config"]),
            ]:
                g.read(
                    "/usr/bin/install",
                    "-o",
                    "root",
                    "-g",
                    "wheel",
                    "-m",
                    mode,
                    src,
                    dst,
                    admin=True,
                )
                installed.append((dst, h))
                check_file(g, s, dst, h)
            if preload:
                plugin = base + "/plugin"
                s.mkdir(plugin, 0o700)
                info["preload"] = {}
                prepare(g, s, plugin, preload, info["preload"], service=True, folder=folder)
                with install_plugin(g, s, plugin, info["preload"], hold=True):
                    write(folder / "armed.json", info)
            else:
                write(folder / "armed.json", info)
        except Exception:
            for dst, h in reversed(installed):
                check_file(g, s, dst, h)
                g.read("/bin/rm", dst, admin=True)
            g.read("/bin/rmdir", BASE, admin=True)
            raise
    return info


def verify(folder):
    info = json.loads((folder / "armed.json").read_bytes())
    end = json.loads((folder / "removed.json").read_bytes())
    log = (folder / "boot.ndjson").read_bytes()
    check(
        hashlib.sha256(log).hexdigest() == end["sha256"]
        and end["removed"]
        and not end["nodes"]
        and not end["clients"]
        and not end["job"],
        "未清理或证据不同",
    )
    rows = [json.loads(line) for line in log.splitlines()]
    check(bool(rows) and rows[-1].get("closed") == 0, "没有完整的开启与关闭回执，启动观察未完成")
    check(not any("server_exit" in row for row in rows), "WindowServer 退出，实验节点已自动撤销")
    check(
        rows[0]["boot"] == end["boot"] != info["boot"]
        and rows[0]["uid"] == 0
        and rows[0]["parent"] == 1,
        "启动身份或关闭状态错误",
    )
    (opened,) = [r for r in rows if r.get("status") == 0]
    if info.get("display_output"):
        (enabled,) = [r for r in rows if "output_status" in r]
        check(enabled["output_status"] == 0 and enabled["time_us"] >= opened["end_us"],
              "主屏颜色输出未开启")
    snaps = [r for r in rows if "entry" in r]
    metal = info.get("mode") in ("serve-pci", "serve-pipe", "serve-surfaces", *DEFERRED)
    check(2 <= len(snaps) <= 54 if metal else len(snaps) == 17, "驱动快照缺失")
    entry = snaps[0]["entry"]
    mode = info.get("mode", "display")
    check(
        mode in ("display", "pci-display", "serve-pci", "serve-pipe", "serve-surfaces", *DEFERRED),
        "开机观察模式错误",
    )
    if mode in DEFERRED:
        activations = [r for r in rows if "activate" in r]
        check(
            len(activations) == 1
            and activations[0]["activate"] == 0
            and opened["end_us"] <= activations[0]["time_us"] <= rows[-1]["time_us"],
            "启动设备未成功激活",
        )
        if info.get("activation_signal") == "ready":
            renewals = [r for r in rows if r.get("staged_renewal")]
            check(
                len(renewals) == 1
                and opened["end_us"] <= renewals[0]["time_us"] < activations[0]["time_us"],
                "初始保活与 Metal 激活时序不符",
            )
        if info.get("transaction_signal") == "transactions":
            signals = [r for r in rows if "transactions" in r]
            check(
                len(signals) == 1
                and signals[0]["transactions"] == 0
                and activations[0]["time_us"] < signals[0]["time_us"] <= rows[-1]["time_us"],
                "显示事务未在 Metal 激活后单独启用",
            )
    for r in snaps:
        validate_access(r, entry, (MODES | PCI_MODES | SYSTEM_MODES)[mode])
    final = snaps[-1]
    check(not final["pending"] and not final["dropped"], "最终记录有遗漏")
    phases = [r for r in rows if "ws" in r]
    check(
        [r["phase"] for r in phases] == ["begin", "published"] + ["observe"] * (len(snaps) - 1)
        and all(0 < r["process_count"] < 2048 for r in phases),
        "时序样本不完整",
    )
    for old, new in itertools.pairwise(snaps):
        check(
            old["events"] <= new["events"] and old["pipe_attempts"] <= new["pipe_attempts"],
            "驱动累计计数回退",
        )
    (ws,) = phases[-1]["ws"]
    check(str(ws["pid"]) == end["ws"] and ws["uid"] == 88, "图形进程发生更换")
    return {
        "entry": entry,
        "opened_us": opened["end_us"],
        "ws": ws,
        "lead_us": ws["start_us"] - opened["end_us"],
        "published_before_ws": not phases[1]["ws"] and ws["start_us"] > opened["end_us"],
        "pipe_attempts": final["pipe_attempts"],
        "events": final["events"],
        "window_server": [r for r in final["rows"] if r["pid"] == ws["pid"]],
        "opens": [r for r in final["rows"] if r["kind"] == 1],
    }


def published(g, s, folder):
    meta = json.loads((folder / "armed.json").read_bytes())
    check(
        meta.get("mode") in ("serve-pci", "serve-pipe", "serve-surfaces", *DEFERRED)
        and meta["boot"] != g.boot(),
        "开机发布凭据不符",
    )
    owned(s, BASE, stat.S_ISDIR)
    check_file(g, s, EXE, meta["executable"])
    check_file(g, s, CONFIG, meta["config"])
    owned(s, LOG, stat.S_ISREG)
    lines = g.read("/usr/bin/head", "-n", "64", LOG, admin=True).splitlines()
    header = json.loads(lines[0])
    check(
        header["boot"] == g.boot()
        and header["parent"] == 1
        and header["uid"] == 0
        and "state = running" in inspect(g),
        "启动会话不一致",
    )
    first = next(json.loads(x) for x in lines if x.startswith('{"version":'))
    node = wait_node(g, meta["mode"])
    validate_access(first, node["IORegistryEntryID"], SYSTEM_MODES[meta["mode"]])
    return node


def stop_publication(g, s, folder):
    if not exposed(g):
        return
    node = published(g, s, folder)
    if "done" not in s.listdir(BASE):
        g.read("/bin/mkdir", "-m", "700", BASE + "/done", admin=True)
    retiring = (
        node["IORegistryEntryID"]
        if node["JKPublicationMode"] == DEFERRED["control-metal"]
        else None
    )
    wait_node(g, None, retiring=retiring)


def renew(g, s, node):
    check(exposed(g) == [node], "主屏启动节点已失效")
    owned(s, BASE, stat.S_ISDIR)
    g.read("/usr/bin/touch", BASE + "/live", admin=True)
    owned(s, BASE + "/live", stat.S_ISREG)


def stage(g, s, node, folder):
    meta = json.loads((folder / "armed.json").read_bytes())
    if meta.get("activation_signal") != "ready":
        return
    check(
        meta["mode"] in DEFERRED
        and "ready" not in s.listdir(BASE)
        and not node["MetalPluginName"]
        and not node["MetalPluginClassName"],
        "启动节点已激活，不能再次接续",
    )
    renew(g, s, node)
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        records = g.read("/usr/bin/tail", "-n", "12", LOG, admin=True)
        if any(x.startswith('{"staged_renewal":true,') for x in records.splitlines()):
            check(exposed(g) == [node], "初始保活误触发了 Metal")
            return
        time.sleep(0.2)
    raise TimeoutError("没有收到启动节点的保活记录")


def activate(g, s, node, mode, folder):
    check(
        mode in DEFERRED and not node["MetalPluginName"] and not node["MetalPluginClassName"],
        "检测到已激活节点",
    )
    renew(g, s, node)
    meta = json.loads((folder / "armed.json").read_bytes())
    if meta.get("activation_signal") == "ready":
        g.read("/bin/mkdir", "-m", "700", BASE + "/ready", admin=True)
        owned(s, BASE + "/ready", stat.S_ISDIR)
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        rows = exposed(g)
        if len(rows) == 1 and rows[0]["MetalPluginName"]:
            active = wait_node(g, mode)
            check(
                active
                == node | {"MetalPluginName": "JKIOGPU", "MetalPluginClassName": "JKIOGPUDevice"},
                "激活期间设备被替换",
            )
            return active
        time.sleep(0.15)
    raise TimeoutError("开机节点没有进入 Metal 就绪状态")


def enable_transactions(g, s, node):
    check(
        node["JKPublicationMode"] == DEFERRED["control-metal"]
        and node["MetalPluginName"]
        and node["MetalPluginClassName"]
        and "transactions" not in s.listdir(BASE),
        "显示事务启用的设备或时序不符",
    )
    renew(g, s, node)
    g.read("/bin/mkdir", "-m", "700", BASE + "/transactions", admin=True)
    owned(s, BASE + "/transactions", stat.S_ISDIR)
    deadline = time.monotonic() + 7
    while time.monotonic() < deadline:
        records = g.read("/usr/bin/tail", "-n", "16", LOG, admin=True)
        for line in records.splitlines():
            if line.startswith('{"transactions":'):
                ack = json.loads(line)
                check(
                    ack["transactions"] == 0 and exposed(g) == [node],
                    "显示事务开启失败或发布节点变化",
                )
                return ack
        time.sleep(0.15)
    raise TimeoutError("未收到启用显示事务的回执")


def collect(g, s, folder, *, failed=False):
    info = json.loads((folder / "armed.json").read_bytes())
    owned(s, BASE, stat.S_ISDIR)
    check_file(g, s, EXE, info["executable"])
    check_file(g, s, CONFIG, info["config"])
    boot = g.boot()
    check(boot != info["boot"], "尚未重启")
    if info.get("mode") in ("serve-pci", "serve-pipe", "serve-surfaces", *DEFERRED):
        stop_publication(g, s, folder)
    end = time.monotonic() + 100
    while True:
        state = inspect(g)
        if not state or "state = running" not in state or time.monotonic() >= end:
            break
        time.sleep(1)
    if state:
        g.read(CTL, "bootout", TARGET, admin=True)
    check(not inspect(g), "一次性启动任务仍在运行")
    record = b""
    if "boot.ndjson" in s.listdir(BASE):
        owned(s, LOG, stat.S_ISREG)
        record = g.read("/bin/cat", LOG, admin=True).encode() + b"\n"
        (folder / "boot.ndjson").write_bytes(record)
    if "preload" in info:
        boot_files(g, s, info["preload"]["signed"], remove=True)
    if "live" in s.listdir(BASE):
        owned(s, BASE + "/live", stat.S_ISREG)
        g.read("/bin/rm", BASE + "/live", admin=True)
    if info.get("activation_signal") == "ready" and "ready" in s.listdir(BASE):
        owned(s, BASE + "/ready", stat.S_ISDIR)
        g.read("/bin/rmdir", BASE + "/ready", admin=True)
    if info.get("mode") == "control-metal" and "transactions" in s.listdir(BASE):
        owned(s, BASE + "/transactions", stat.S_ISDIR)
        g.read("/bin/rmdir", BASE + "/transactions", admin=True)
    for path in [CONFIG, EXE] + ([LOG] if record else []):
        g.read("/bin/rm", path, admin=True)
    if "done" in s.listdir(BASE):
        g.read("/bin/rmdir", BASE + "/done", admin=True)
    g.read("/bin/rmdir", BASE, admin=True)
    summary = {
        "boot": boot,
        "exit": [line.strip() for line in state.splitlines() if "last exit code =" in line],
        "ws": g.read("/usr/bin/pgrep", "-x", "WindowServer"),
        "nodes": exposed(g),
        "clients": owners(g.ssh),
        "job": bool(inspect(g)),
        "sha256": hashlib.sha256(record).hexdigest(),
        "removed": LABEL not in s.listdir(PARENT)
        and LABEL + ".plist" not in s.listdir(DAEMONS)
        and ("preload" not in info or "JKIOGPU.bundle" not in s.listdir(PLUGINS)),
    }
    write(folder / "removed.json", summary)
    if failed:
        check(
            summary["removed"] and not summary["clients"] and not summary["nodes"] and not summary["job"],
            "启动试验失败且未完整回收",
        )
        return
    result = verify(folder)
    write(folder / "study.json", result)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user")
    parser.add_argument("--host-key")
    parser.add_argument(
        "--display-pipe", action="store_true", help="提供显示管线绑定与能力查询，仍不支持事务"
    )
    parser.add_argument("--pci", action="store_true", help="在 VMware 显示控制器下挂接加速器")
    parser.add_argument(
        "--metal", action="store_true", help="配合 --pci 为后续服务保留同一启动节点，最长四分钟"
    )
    option = parser.add_mutually_exclusive_group(required=True)
    option.add_argument(
        "--arm-for-next-boot",
        action="store_true",
        help="为下一次启动安装一次性显示观察任务，程序不重启客体",
    )
    option.add_argument("--collect", help="重启后收集指定 artifacts 子目录的结果，卸载并移除启动项")
    option.add_argument("--verify", type=Path, help="离线核对记录")
    parser.add_argument(
        "--surface-client",
        action="store_true",
        help="同时开放类型 0 的调用方缓冲区表面，需要主屏模式",
    )
    args = parser.parse_args()
    if args.verify:
        print(json.dumps(verify(args.verify), indent=2))
    else:
        check(args.user and args.host_key, "实机操作需要账号和公钥指纹")
        cfg = preflight(require_media=False)
        folder = (
            (CACHE / args.collect).resolve()
            if args.collect
            else CACHE / datetime.now().strftime("boot-display-%Y%m%d-%H%M%S-%f")
        )
        valid_parent = folder.parent.resolve() == CACHE.resolve()
        session_boot = (
            args.collect
            and folder.name == "boot"
            and folder.parent.name.startswith(("system-service-", "surface-mix-"))
            and folder.parent.parent == CACHE.resolve()
        )
        check(valid_parent or session_boot, "验收目录错误")
        if args.collect:
            check(
                (folder / "armed.json").is_file() and not (folder / "removed.json").exists(),
                "未找到待收集的启动任务或已移除",
            )
        if args.arm_for_next_boot:
            folder.mkdir()
        print(folder, flush=True)
        login = getpass.getpass("Tahoe local account: ")
        with (
            exclusive(),
            session(cfg, args.user, args.host_key, login=login) as ssh,
            ssh.open_sftp() as s,
        ):
            g = Guest(ssh, login)
            if args.collect:
                print(json.dumps(collect(g, s, folder), indent=2))
            else:
                arm(
                    g,
                    s,
                    cfg,
                    folder,
                    pci=args.pci,
                    metal=args.metal,
                    pipe=args.display_pipe,
                    surfaces=args.surface_client,
                )
                print("已部署，下次启动后使用 --collect", folder.name)
