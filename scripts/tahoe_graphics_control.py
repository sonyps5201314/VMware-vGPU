"""核实 JKVgpuDeviceControl、显示控制器和主屏设备的真实归属。"""

import json
import plistlib
import re
import time

from prepare_tahoe import ROOT, check, digest
from tahoe_catalog import (
    DEFERRED,
    aqua,
    display_link,
    graphics_controls,
    validate_access,
)
from tahoe_driver import write
from tahoe_ssh import command


def capability_reader(g, s, tools, info):
    source = ROOT / "guest-metal/DisplayOpen.c"
    src = tools + "/DisplayOpen.c"
    exe = tools + "/pipe-query"
    s.put(str(source), src)
    check(
        digest(source) == g.read("/usr/bin/shasum", "-a", "256", src).split()[0],
        "能力查询程序传输错误",
    )
    g.read(
        "/usr/bin/xcrun",
        "clang",
        "-arch",
        "x86_64",
        "-Wall",
        "-Wextra",
        "-Werror",
        src,
        "-framework",
        "CoreFoundation",
        "-framework",
        "IOKit",
        "-o",
        exe,
    )
    info["pipe_query"] = {
        "source": digest(source),
        "binary": g.read("/usr/bin/shasum", "-a", "256", exe).split()[0],
    }

    def read(entry, expected):
        detail = json.loads(g.read(exe, str(entry), "--capabilities"))
        (result,) = detail["opens"]
        check(
            detail["entry"] == entry
            and result["type"] == 4
            and result["result"] == result["capabilities"] == 0
            and result["pipe_supported"] == 1
            and result["enabled"] == int(expected)
            and result["disabled"] == int(not expected),
            "独立查询得到的事务能力不符",
        )
        return detail

    return read


def exercise_modes(g, s, tools, info, renew, diagnose):
    from tahoe_display_pipe import RESOLUTION, main_display
    from vm_screen import screen

    display = main_display(info["active"])
    original = [display["width"], display["height"]]
    alternate = [2048, 1280] if original != [2048, 1280] else [1920, 1200]
    modes = info["modes"] = {
        "tool": g.read("/usr/bin/shasum", "-a", "256", RESOLUTION).split()[0],
        "original": original,
        "alternate": alternate,
        "steps": [],
    }

    def resize(size):
        renew()
        g.read(RESOLUTION, *map(str, size))
        time.sleep(0.9)

    with screen(g.ssh.get_transport().get_username(), g.login) as capture:

        def observe(stage):
            renew()
            view = aqua(g, s, tools, "mode-" + stage)
            with capture() as image:
                actual = list(image.size)
            modes["steps"].append(
                {
                    "name": stage,
                    "snapshot": view,
                    "vix": actual,
                    "route": diagnose(),
                    "ws": g.read("/usr/bin/pgrep", "-x", "WindowServer"),
                }
            )

        observe("before")
        try:
            resize(alternate)
            observe("alternate")
        finally:
            # 设备即使中途撤销也要通过原 VMware Tools 实用程序恢复原分辨率。
            g.read(RESOLUTION, *map(str, original))
            time.sleep(0.9)
        observe("restored")
    verify_modes(info)


def verify_modes(run):
    mode = run["modes"]
    entry = run["main_device"]
    expected = mode["original"]
    other = mode["alternate"]
    (initial,) = [d for d in run["active"]["displays"] if d["main"]]
    check(
        expected == [initial["width"], initial["height"]]
        and expected != other
        and [t["name"] for t in mode["steps"]] == ["before", "alternate", "restored"],
        "分辨率验证阶段缺失或原始尺寸不符",
    )
    for step, size in zip(mode["steps"], [expected, other, expected], strict=True):
        data = step["snapshot"]
        (current,) = [d for d in data["displays"] if d["main"]]
        route = step["route"]
        check(
            step["ws"] == run["window_server"]
            and step["vix"] == size == [current["width"], current["height"]]
            and display_link(data, entry) == run["route"]
            and current["gpu"]["id"] == data["default"]["id"] == entry
            and entry == route["default"]["registry"] == route["current"] == route["iokit"]["entry"]
            and route["default"]["port"] == route["screen"]["port"] == route["iokit"]["port"] != 0,
            "切换显示模式时尺寸、窗口会话或显示器设备发生异常",
        )
    return [s["vix"] for s in mode["steps"]]


def parse_tree(roots, control):
    def children(root, cls):
        return [r for r in root.get("IORegistryEntryChildren", []) if r.get("IOObjectClass") == cls]

    matches = []
    for pci in roots:
        if not all(
            pci.get(key) == val.to_bytes(4, "little")
            for key, val in (("vendor-id", 0x15AD), ("device-id", 0x405), ("class-code", 0x30000))
        ):
            continue
        if children(pci, "VMwareGfx"):
            matches.append(pci)
    check(len(matches) == 1, "没有唯一的 VMware 显示设备")
    (pci,) = matches
    (gfx,) = children(pci, "VMwareGfx")
    (fb,) = children(gfx, "VMwareFramebuffer")
    (service,) = children(pci, "JKVgpuDeviceControl")
    (accel,) = children(pci, "JKVgpuPublished")
    ids = {
        k: r["IORegistryEntryID"]
        for k, r in {
            "pci": pci,
            "graphics": gfx,
            "framebuffer": fb,
            "control": service,
            "accelerator": accel,
        }.items()
    }
    check(
        len(set(ids.values())) == 5
        and min(ids.values()) > 0
        and ids["control"] == control["IORegistryEntryID"]
        and ids["framebuffer"] == service["JKFramebufferID"] == control["JKFramebufferID"]
        and ids["accelerator"] == service["JKAcceleratorID"] == control["JKAcceleratorID"]
        and fb["IOAccelIndex"] == accel["IOAccelIndex"] == 0
        and fb["IOAccelTypes"].endswith("/JKVgpuPublished")
        and accel["JKPublicationMode"] == DEFERRED["control-metal"],
        "控制器和加速器的 framebuffer 关联不符",
    )
    info = {**ids, "path": fb["IOAccelTypes"], "init_flags": service.get("JKInitFlags")}
    props = accel.get("AcceleratorProperties", {})
    if "IOAccelDisplayPipeCapabilities" in props:
        info["capabilities"] = props["IOAccelDisplayPipeCapabilities"]
    return info


def topology(g):
    (control,) = graphics_controls(g)
    agdc = plistlib.loads(
        command(
            g.ssh, ["/usr/sbin/ioreg", "-a", "-r", "-c", "AppleGraphicsDeviceControl", "-d", "1"]
        )
    )
    check(
        any(x["IORegistryEntryID"] == control["IORegistryEntryID"] for x in agdc),
        "控制节点没有匹配图形设备控制基类",
    )
    data = command(g.ssh, ["/usr/sbin/ioreg", "-a", "-r", "-l", "-c", "IOPCIDevice", "-d", "4"])
    return parse_tree(plistlib.loads(data), control)


def capture(g, folder, ws):
    check(g.read("/usr/bin/pgrep", "-x", "WindowServer") == str(ws), "记录前桌面进程已变化")
    rule = (
        '(process == "WindowServer" AND (eventMessage CONTAINS[c] "display pipe" '
        'OR eventMessage CONTAINS[c] "GPU capabilities" OR eventMessage CONTAINS "JKIOGPU" '
        'OR eventMessage CONTAINS "gpu 0x" OR eventMessage CONTAINS[c] "compositor activated" '
        'OR eventMessage CONTAINS "AGDC" OR eventMessage CONTAINS "IOPresentment" '
        'OR senderImagePath CONTAINS "IOPresentment" '
        'OR eventMessage CONTAINS "Attempting to get capabilities" '
        'OR eventMessage CONTAINS "Failed to create MetalDevice")) '
        'OR (process == "kernel" AND eventMessage CONTAINS "WindowServer" AND eventMessage CONTAINS "JKIOGPU")'
    )
    rc, out, _ = g.execute(
        [
            "/usr/bin/log",
            "show",
            "--last",
            "boot",
            "--info",
            "--style",
            "compact",
            "--predicate",
            rule,
        ],
        admin=True,
        timeout=40,
        allow_failure=True,
    )
    check(rc == 0, "无法读取本次启动的显示日志")
    lines = [
        t.rstrip()
        for t in out.splitlines()
        if f"WindowServer[{ws}:" in t
        or t.startswith("gpu 0x")
        or ("library_validation_failure" in t and f"WindowServer({ws})" in t)
    ]
    check(lines, "缺少窗口服务日志")
    path = folder / "display-service.txt"
    path.write_text("\n".join(lines) + "\n", encoding="utf8", newline="\n")
    write(
        folder / "composition.json",
        {
            "boot": g.boot(),
            "ws": str(ws),
            "logs": [
                t for t in lines if "compositor activated" in t or "display pipe" in t.lower()
            ],
        },
    )
    return digest(path)


def registrations(lines, ws, pci):
    # 一次注册中只接受紧随该行、同一 GPU 编号的设备。不可拼接多个注册事件。
    records = []
    record = None
    token = None
    for line in lines.splitlines():
        header = re.search(rf"WindowServer\[{ws}:\w+\].* \(reg\) gpu (0x[\da-fA-F]+)\b", line)
        if header:
            record = {}
            records.append(record)
            token = header[1]
            continue
        if record is None:
            continue
        row = re.match(r"gpu (0x[\da-fA-F]+)\s+(\S+)\s+(0x[\da-fA-F]+)\b", line)
        if not row or row[1] != token:
            record = None
        elif row[2] in ("pci", "fb0:0", "agdc", "accel"):
            check(row[2] not in record, "GPU 注册记录存在重复字段")
            record[row[2]] = int(row[3], 16)
    return [r for r in records if r.get("pci") == pci]


def verify(folder):
    run = json.loads((folder / "stopped.json").read_bytes())
    early = folder / "boot"
    path = early / "display-service.txt"
    ws = int(run["window_server"])
    tree = run["graphics"]
    snap = run["access"]["before_close"]
    lines = path.read_text(encoding="utf8")
    entry = tree["accelerator"]
    check(
        run["clean_checkout"]
        and run["defer"] == "control-metal"
        and run["primary"]
        and run["removed"]
        and run["withdrawn"]
        and not run["nodes"]
        and not run["clients"]
        and run["boot"] == run["boot_after"]
        and ws == int(run["ws_after"]) == run["boot_study"]["ws"]["pid"]
        and entry
        == run["main_device"]
        == run["node"]["IORegistryEntryID"]
        == run["control"]["JKAcceleratorID"]
        == run["route"]["accelerator"]
        and tree["framebuffer"] == run["control"]["JKFramebufferID"] == run["route"]["framebuffer"]
        and tree["control"] == run["control"]["IORegistryEntryID"]
        and digest(path) == run["display_log"],
        "控制服务、显示器、日志或清理状态不符",
    )
    if run["remaining_controls"]:
        release = json.loads((early / "control-release.json").read_bytes())
        check(
            release["before"] == run["boot"] != release["after"]
            and release["retained"] == run["remaining_controls"] == [run["control"]]
            and not release["controls"]
            and not release["nodes"]
            and not release["clients"]
            and release["driver"] == run["driver"]["loaded"],
            "未核实重启后图形控制节点已经回收",
        )
    validate_access(snap, entry, DEFERRED["control-metal"])
    rows = snap["rows"]
    check(not snap["dropped"] and not snap["pending"], "显示访问记录不完整")

    def calls(kind, key, *, owner=None):
        return sum(
            r["count"]
            for r in rows
            if r["kind"] == kind
            and r["key"] == key
            and not r["result"]
            and (owner is None or r["pid"] == owner)
        )

    check(calls(17, 1) > 0, "未看到系统读取设备控制描述")
    pairs = registrations(lines, ws, tree["pci"])
    paired = any(
        r.get("agdc") == tree["control"]
        and r.get("accel") == entry
        and r.get("fb0:0") == tree["framebuffer"]
        for r in pairs
    )
    report = {
        "boot": run["boot"],
        "ws": ws,
        "tree": tree,
        "registrations": pairs,
        "paired": paired,
        "description_reads": calls(17, 1),
        "init_writes": calls(18, 3),
        "display_reads": calls(17, 0x980),
        "ws_display_reads": calls(17, 0x980, owner=ws),
        "ws_associations": calls(4, 0, owner=ws),
        "ws_device_opens": calls(1, 5, owner=ws),
        "pipe_lookup_errors": lines.count("Unable to find display pipe for IOFB service"),
        "software_events": lines.count("Software compositor activated"),
        "plugin_refusals": lines.count("library_validation_failure"),
        "attributes": [r for r in rows if r["kind"] in (17, 18)],
    }
    if run["driver"]["package"]["version"] in ("1.15.0", "1.15.1", "1.15.2"):
        check("capabilities" in tree, "缺少本次属性协商的注册表证据")
    if "capabilities" in tree:
        events = [row for row in rows if row["pid"] == ws and row["kind"] in (20, 21, 22)]
        reads = calls(22, 1, owner=ws) + calls(22, 0, owner=ws)
        completion_count = calls(21, 8, owner=ws) + calls(21, 11, owner=ws)
        subscriptions = calls(20, 1, owner=ws)
        check(
            tree["capabilities"] == {"DisplayPipeSupported": True, "TransactionsSupported": True}
            and reads == calls(4, 2, owner=ws)
            and subscriptions <= calls(4, 3, owner=ws)
            and completion_count <= calls(4, 8, owner=ws)
            and (not completion_count or subscriptions),
            "事务能力、通知注册或显示回执不一致",
        )
        report["transactions"] = {
            "reads": reads,
            "subscriptions": subscriptions,
            "callbacks": completion_count,
            "events": events,
        }
        if "transaction_enable" in run:
            before = run["before_transactions"]
            queries = run["pipe_query"]
            events = [
                json.loads(line) for line in (early / "boot.ndjson").read_bytes().splitlines()
            ]
            enabled = [e for e in events if "transactions" in e]
            check(
                enabled == [run["transaction_enable"]]
                and not enabled[0]["transactions"]
                and before["capabilities"]
                == {"DisplayPipeSupported": True, "TransactionsSupported": False}
                and before | {"capabilities": tree["capabilities"]} == tree
                and run["waiting_client"]["status"] == 0
                and run["waiting_client"]["added"]["current"] == entry
                and run["waiting_execution"]["pid"] == run["waiting_client"]["pid"]
                and run["waiting_execution"]["host"]["submits"] == 3
                and run["waiting_execution"]["host"]["readback"] == 49152,
                "同一设备的事务切换记录不一致",
            )

            def first(pid, kind, key):
                (match,) = [
                    r
                    for r in rows
                    if r["pid"] == pid and r["kind"] == kind and r["key"] == key and not r["result"]
                ]
                return match["first"]

            order = [
                first(queries["early"]["pid"], 22, 0),
                first(run["waiting_client"]["pid"], 1, 5),
                first(events[0]["pid"], 25, 1),
                first(queries["ready"]["pid"], 22, 1),
            ]
            check(
                order == sorted(set(order))
                and calls(25, 1) == 1
                and queries["early"]["entry"] == queries["ready"]["entry"] == entry,
                "事务激活未遵守实际 Metal 客户端的打开顺序",
            )
            report["transactions"].update(
                order=order, ws_before=calls(22, 0, owner=ws), ws_after=calls(22, 1, owner=ws)
            )
        ws_rows = [r for r in rows if r["pid"] == ws]
        dims = [
            {"width": r["key"], "height": r["result"], "count": r["count"]}
            for r in ws_rows
            if r["kind"] == 24
        ]
        queries = [r for r in ws_rows if r["kind"] == 23]
        check(
            sum(d["count"] for d in dims) == calls(17, 0x921, owner=ws)
            and sum(q["count"] for q in queries if q["result"] == 0) == calls(17, 0x711, owner=ws),
            "成功的显示能力调用与驱动明细计数不同",
        )
        report["presentment"] = {
            "objects": lines.count("Successfully created presentment object type: 1024"),
            "capability_errors": lines.count("Unable to acquire capabilities"),
            "no_devices": lines.count("capabilities with no devices"),
            "dimensions": dims,
            "queries": queries,
            "attributes": [r for r in ws_rows if r["kind"] in (17, 18, 19)],
        }
    if "modes" in run:
        check(
            json.loads((folder / "modes.json").read_bytes()) == run["modes"],
            "切换记录与停服报告不一致",
        )
        report["modes"] = verify_modes(run)
    return report
