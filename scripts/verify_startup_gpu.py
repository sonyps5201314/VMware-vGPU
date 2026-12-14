"""核对跨页的驱动访问记录和开机前插件安装实验。"""

import argparse
import json
from pathlib import Path

from prepare_tahoe import check, digest
from tahoe_boot_display import verify as boot
from tahoe_catalog import PCI_MODES, SYSTEM_MODES, validate_access
from verify_metalcpp_triangle import verify as triangle


def load(p):
    return json.loads(p.read_bytes())


def check_pages(report):
    entry = report["node"]["IORegistryEntryID"]
    calls = report["probes"]
    check(
        report["clean"]
        and report["clean_checkout"]
        and report["withdrawn"]
        and len({r["pid"] for r in calls}) == len(calls) == 50,
        "校准进程或退出状态错误",
    )
    history = report["access"]
    for stage, size in [
        ("published", 0),
        *[(f"sample{i}", i) for i in range(10, 51, 10)],
        ("before_close", 50),
    ]:
        snap = history[stage]
        validate_access(snap, entry, PCI_MODES["pci-display"])
        check(
            snap["pending"] == snap["dropped"] == 0 and snap["pipe_attempts"] == size,
            "有未完成或缺失的打开请求",
        )
        for client in calls[:size]:
            check(
                client["entry"] == entry
                and client["property_mask"] == 8
                and [(v["type"], v["result"], v["handle"]) for v in client["opens"]]
                == [(4, 0xE00002C7, 0), (5, 0, 1)],
                "独立 IOServiceOpen 回执错误",
            )
            rows = [r for r in snap["rows"] if r["pid"] == client["pid"]]
            expected = [(2, k, int(k == 4), 1) for k in range(1, 7)] + [
                (1, 4, 0xE00002C7, 1),
                (1, 5, 0, 1),
            ]
            check(
                [(r["kind"], r["key"], r["result"], r["count"]) for r in rows] == expected,
                "校准进程的跨页记录不完整或顺序错误",
            )
    final = history["before_close"]
    return {
        "entry": entry,
        "processes": 50,
        "events": final["events"],
        "rows": len(final["rows"]),
        "pages": (len(final["rows"]) + 127) // 128,
    }


def verify(folder):
    pages = check_pages(load(folder / "pages.json"))
    service = load(folder / "stopped.json")
    trial = boot(folder / "boot")
    arm = load(folder / "boot/armed.json")
    check(
        arm["preload"]["signed"] == service["signed"]
        and arm["preload"]["binaries"] == service["binaries"]
        and service["clean_checkout"]
        and service["preinstalled"]
        and service["removed"]
        and service["withdrawn"]
        and service["boot_study"] == trial
        and service["main_device"] == trial["entry"] == service["diagnosis"]["current"]
        and not service["clients"]
        and not service["nodes"]
        and digest(folder / "host.txt") == service["host_sha256"]
        and digest(folder / "provider.txt") == service["provider_sha256"],
        "启动插件、主屏设备或回收记录不符",
    )
    header = service["access"]["before_close"]
    validate_access(header, trial["entry"], SYSTEM_MODES["serve-surfaces"])
    check(header["pending"] == header["dropped"] == 0, "开机后存在未记录的事件")
    ws = trial["ws"]["pid"]
    messages = (folder / "boot/display-service.txt").read_text(encoding="utf-8").splitlines()
    denials = [
        line
        for line in messages
        if "library_validation_failure" in line
        and f"WindowServer({ws})" in line
        and "JKIOGPU.bundle" in line
    ]
    app = triangle(folder)
    return {
        "pages": pages,
        "rows": len(header["rows"]),
        "events": header["events"],
        "dropped": header["dropped"],
        "ws": ws,
        "plugin_failures": len(denials),
        "primary": trial["entry"],
        "apple_draws": app["host"]["draws"],
        "window_server_type5": sum(
            r["count"]
            for r in trial["opens"]
            if r["key"] == 5 and r["pid"] == ws and not r["result"]
        ),
    }


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path)
    print(json.dumps(verify(p.parse_args().folder), indent=2))
