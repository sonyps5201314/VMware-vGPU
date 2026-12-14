"""在独立的普通进程中验证类型 0 的调用方缓冲区以及锁定规则。"""

import argparse
import getpass
import json
import subprocess
from datetime import datetime
from pathlib import Path

from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import (
    CATALOG_HEADER,
    SYSTEM_MODES,
    exposed,
    publication,
    validate_access,
)
from tahoe_driver import Guest, driver_config, exclusive, staging, write
from tahoe_launchd import loaded
from tahoe_multiplex import owners
from tahoe_probe import preflight
from tahoe_ssh import session
from tahoe_system_metal import PARENT


def verify(folder):
    run = json.loads((folder / "observed.json").read_bytes())
    sample = run["test"]
    node = run["node"]["IORegistryEntryID"]
    check(
        run["rc"] == 0
        and run["withdrawn"]
        and run["boot"] == run["boot_after"]
        and run["ws"] == run["ws_after"]
        and not run["nodes"]
        and not run["clients"]
        and sample["entry"] == node
        and sample["pid"] != int(run["ws"])
        and sample["reuse"]
        and sample["pixels"] == 127 * 53
        and sample["bytes"] == 512 * 53
        and sample["padding"] == 4 * 53,
        "表面数据或退出状态错误",
    )
    final = run["access"]["before_close"]
    validate_access(final, node, SYSTEM_MODES["serve-surfaces"])
    check(final["pending"] == final["dropped"] == 0, "驱动统计不完整")
    rows = [r for r in final["rows"] if r["pid"] == sample["pid"]]
    counts = {(r["kind"], r["key"], r["result"]): r["count"] for r in rows}
    version = run["driver"]["package"]["version"]
    placed = version != "1.7.0"
    flush = version not in ("1.7.0", "1.8.0")
    if flush:
        check(counts.get((7, 10, 0xE00002C7)) == 1, "自带缓冲区不能作为主屏刷新")
    if placed:
        check(
            counts.get((10, 1, 0xE00002E2)) == counts.get((7, 0, 0xE00002E2)) == 1,
            "普通进程不应取得主屏映射",
        )
    check(
        counts.get((1, 0, 0)) == 2
        and counts.get((7, 7, 0)) == 2
        and counts.get((7, 17, 0)) == (2 if placed else 1)
        and all(counts.get((7, k, 0)) == 1 for k in (0, 1, 3, 4)),
        "表面标识、形状或锁定次数错误",
    )
    check(
        sum(r["count"] for r in rows if r["kind"] == 7 and r["result"] != 0)
        == (7 if placed else 8) + int(flush),
        "错误请求计数不符",
    )
    return {"sample": sample, "calls": rows}


def run(g, s, cfg, folder):
    name, bundle, _, target, _ = driver_config("catalog")
    driver = g.observe(s, name, bundle, target)
    check(
        driver["package"] == target
        and driver["disk"] == driver["loaded"] == driver["aux"] == target["uuid"]
        and not loaded(g)
        and not owners(g.ssh)
        and not exposed(g)
        and not g.read("/bin/ls", "-A", PARENT),
        "驱动或系统服务状态不符",
    )
    ws = ("/usr/bin/pgrep", "-x", "WindowServer")
    info = {
        "boot": g.boot(),
        "ws": g.read(*ws),
        "driver": driver,
        "vmx": cfg["vmx_pids"],
        "sources": {},
        "binaries": {},
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT),
    }
    try:
        with staging(g.ssh, s) as base:
            for src in (
                CATALOG_HEADER,
                ROOT / "guest-metal/CatalogControl.c",
                ROOT / "guest-metal/SurfaceOpen.c",
            ):
                dst = base + "/" + src.name
                s.put(str(src), dst)
                info["sources"][src.name] = digest(src)
                check(
                    g.read("/usr/bin/shasum", "-a", "256", dst).split()[0] == digest(src),
                    "源码传输摘要不符",
                )
            for src, exe in (
                ("CatalogControl.c", "catalog-control"),
                ("SurfaceOpen.c", "surface-open"),
            ):
                target_path = base + "/" + exe
                rc, out, err = g.execute(
                    [
                        "/usr/bin/xcrun",
                        "clang",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        "-arch",
                        "x86_64",
                        "-DJK_SYSTEM_SERVICE=1",
                        base + "/" + src,
                        "-framework",
                        "IOKit",
                        "-framework",
                        "CoreFoundation",
                        "-o",
                        target_path,
                    ],
                    allow_failure=True,
                )
                (folder / (exe + "-build.txt")).write_text(out + err, encoding="utf8")
                check(not rc, "客体程序编译失败 " + err[:220])
                s.get(target_path, str(folder / exe))
                info["binaries"][exe] = digest(folder / exe)
            with publication(g, base, "serve-surfaces", info, observe=True) as (entry, renew, read):
                renew()
                rc, out, err = g.execute(
                    [base + "/surface-open", str(entry)], allow_failure=True, timeout=8
                )
                info.update(rc=rc, error=err[:220])
                read("after_surface")
                if not rc:
                    info["test"] = json.loads(out)
    finally:
        info.update(
            boot_after=g.boot(), ws_after=g.read(*ws), nodes=exposed(g), clients=owners(g.ssh)
        )
        write(folder / "observed.json", info)
    check(info["rc"] == 0, f"表面检查未通过，阶段 {info['rc']}")
    return verify(folder)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user")
    parser.add_argument("--host-key")
    parser.add_argument("--verify", type=Path)
    args = parser.parse_args()
    if args.verify:
        print(json.dumps(verify(args.verify), indent=2))
    else:
        check(args.user and args.host_key, "测试需要桌面用户和已核对的主机指纹")
        cfg = preflight(require_media=False)
        folder = CACHE / datetime.now().strftime("ioaccel-surface-%Y%m%d-%H%M%S-%f")
        folder.mkdir()
        print(folder, flush=True)
        login = getpass.getpass("Tahoe local account: ")
        with (
            exclusive(),
            session(cfg, args.user, args.host_key, login=login) as ssh,
            ssh.open_sftp() as s,
        ):
            result = run(Guest(ssh, login), s, cfg, folder)
        write(folder / "verified.json", result)
        print(result["sample"])
