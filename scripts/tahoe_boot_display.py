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
from tahoe_catalog import CATALOG_HEADER, MODES, PCI_MODES, exposed, validate_access
from tahoe_driver import Guest, driver_config, exclusive, staging, write
from tahoe_launchd import CTL, PARENT, loaded, owned
from tahoe_multiplex import owners
from tahoe_probe import preflight
from tahoe_ssh import session
from tahoe_system_metal import PARENT as PLUGINS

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


def compile_study(g, s, base, folder, pci=False):
    sources = {}
    for src in [ROOT / "guest-metal/CatalogControl.c", CATALOG_HEADER]:
        dst = base + "/" + src.name
        s.put(str(src), dst)
        sources[src.name] = digest(src)
        check(
            g.read("/usr/bin/shasum", "-a", "256", dst).split()[0] == digest(src),
            "启动检查源码传输失败",
        )
    args = [
        "/usr/bin/xcrun",
        "clang",
        "-arch",
        "x86_64",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-DJK_BOOT_DISPLAY=2" if pci else "-DJK_BOOT_DISPLAY=1",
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


def arm(g, s, cfg, folder, *, pci=False):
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
    spec = {
        "Label": LABEL,
        "ProgramArguments": [EXE],
        "RunAtLoad": True,
        "KeepAlive": False,
        "Umask": 0o077,
    }
    data = plistlib.dumps(spec)
    with staging(g.ssh, s) as base:
        info["mode"] = "pci-display" if pci else "display"
        info["sources"] = compile_study(g, s, base, folder, pci)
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
    check(
        rows[0]["boot"] == end["boot"] != info["boot"]
        and rows[0]["uid"] == 0
        and rows[0]["parent"] == 1,
        "启动身份或关闭状态错误",
    )
    (opened,) = [r for r in rows if r.get("status") == 0]
    snaps = [r for r in rows if "entry" in r]
    check(len(snaps) == 17, "驱动快照缺失")
    entry = snaps[0]["entry"]
    mode = info.get("mode", "display")
    check(mode in ("display", "pci-display"), "开机观察只允许无插件显示模式")
    for r in snaps:
        validate_access(r, entry, (MODES | PCI_MODES)[mode])
    final = snaps[-1]
    check(not final["pending"] and not final["dropped"], "最终记录有遗漏")
    phases = [r for r in rows if "ws" in r]
    check(
        [r["phase"] for r in phases] == ["begin", "published"] + ["observe"] * 16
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


def collect(g, s, folder):
    info = json.loads((folder / "armed.json").read_bytes())
    owned(s, BASE, stat.S_ISDIR)
    check_file(g, s, EXE, info["executable"])
    check_file(g, s, CONFIG, info["config"])
    boot = g.boot()
    check(boot != info["boot"], "尚未重启")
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
    for path in [CONFIG, EXE] + ([LOG] if record else []):
        g.read("/bin/rm", path, admin=True)
    g.read("/bin/rmdir", BASE, admin=True)
    summary = {
        "boot": boot,
        "exit": [line.strip() for line in state.splitlines() if "last exit code =" in line],
        "ws": g.read("/usr/bin/pgrep", "-x", "WindowServer"),
        "nodes": exposed(g),
        "clients": owners(g.ssh),
        "job": bool(inspect(g)),
        "sha256": hashlib.sha256(record).hexdigest(),
        "removed": LABEL not in s.listdir(PARENT) and LABEL + ".plist" not in s.listdir(DAEMONS),
    }
    write(folder / "removed.json", summary)
    result = verify(folder)
    write(folder / "study.json", result)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user")
    parser.add_argument("--host-key")
    parser.add_argument("--pci", action="store_true", help="在 VMware 显示控制器下挂接加速器")
    option = parser.add_mutually_exclusive_group(required=True)
    option.add_argument(
        "--arm-for-next-boot",
        action="store_true",
        help="为下一次启动安装一次性显示观察任务，程序不重启客体",
    )
    option.add_argument("--collect", help="重启后收集指定 artifacts 子目录的结果，卸载并移除启动项")
    option.add_argument("--verify", type=Path, help="离线核对记录")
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
        check(folder.parent.resolve() == CACHE.resolve(), "验收目录错误")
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
                arm(g, s, cfg, folder, pci=args.pci)
                print("已部署，下次启动后使用 --collect", folder.name)
