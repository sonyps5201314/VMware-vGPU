"""只在专用 Tahoe 机用五十个独立进程校准类型 4、类型 5 和跨页目录快照。"""

import argparse
import getpass
import json
import subprocess
from datetime import datetime

from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import build_probes, exposed, publication
from tahoe_driver import Guest, driver_config, exclusive, staging, write
from tahoe_launchd import loaded
from tahoe_metal import console_ready
from tahoe_multiplex import owners
from tahoe_probe import preflight
from tahoe_ssh import session
from tahoe_system_metal import PARENT
from verify_startup_gpu import check_pages


def run(g, s, folder):
    name, bundle, _, target, _ = driver_config("catalog")
    driver = g.observe(s, name, bundle, target)
    check(
        driver["package"] == target
        and driver["disk"] == driver["aux"] == driver["loaded"] == target["uuid"]
        and not loaded(g)
        and not owners(g.ssh)
        and not exposed(g)
        and not g.read("/bin/ls", "-A", PARENT),
        "请先核对目录驱动并停服",
    )
    ws = ("/usr/bin/pgrep", "-x", "WindowServer")
    report = {
        "boot": g.boot(),
        "ws": g.read(*ws),
        "console": console_ready(g.ssh),
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT),
        "probes": [],
    }
    with staging(g.ssh, s) as base:
        report["tools"] = build_probes(g, s, base, folder)
        src = ROOT / "guest-metal/DisplayOpen.c"
        remote = base + "/DisplayOpen.c"
        s.put(str(src), remote)
        check(
            g.read("/usr/bin/shasum", "-a", "256", remote).split()[0] == digest(src),
            "校准源文件摘要错误",
        )
        exe = base + "/open-check"
        g.read(
            "/usr/bin/xcrun",
            "clang",
            "-Wall",
            "-Wextra",
            "-Werror",
            remote,
            "-framework",
            "IOKit",
            "-framework",
            "CoreFoundation",
            "-o",
            exe,
        )
        report["tools"]["open-check"] = g.read("/usr/bin/shasum", "-a", "256", exe).split()[0]
        try:
            with publication(g, base, "pci-display", report, observe=True) as (entry, read):
                for i in range(1, 51):
                    report["probes"].append(json.loads(g.read(exe, str(entry))))
                    if not i % 10:
                        read(f"sample{i}")
            report["clean"] = (
                not exposed(g)
                and not owners(g.ssh)
                and g.boot() == report["boot"]
                and g.read(*ws) == report["ws"]
            )
        finally:
            write(folder / "pages.json", report)
    return check_pages(report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    args = parser.parse_args()
    folder = CACHE / datetime.now().strftime("access-pages-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    cfg = preflight(require_media=False)
    login = getpass.getpass("Tahoe local account: ")
    with (
        exclusive(),
        session(cfg, args.user, args.host_key, login=login) as ssh,
        ssh.open_sftp() as s,
    ):
        print(run(Guest(ssh, login), s, folder))
