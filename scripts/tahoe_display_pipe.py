"""在管理员持有的临时发布周期内，分阶段记录显示系统及应用对项目加速器的访问。"""

import json
import time

from prepare_tahoe import ROOT, check, digest
from tahoe_catalog import (
    SYSTEM_MODES,
    aqua,
    build_probes,
    display_link,
    validate_access,
)
from tahoe_multiplex import fields
from tahoe_system_metal import route_diagnostic

RESOLUTION = "/Library/Application Support/VMware Tools/vmware-resolutionSet"
KEYS = {
    1: "MetalPluginName",
    2: "MetalPluginClassName",
    3: "AcceleratorProperties",
    4: "IOAccelIndex",
    5: "IOAccelTypes",
    6: "IOAccelDisplayPipeCapabilities",
}
PHASES = ("published", "active", "resized", "restored", "rendered", "calibrated", "before_close")


def main_display(sample):
    check(
        sample["display_status"] == 0
        and len(sample["displays"]) == 1
        and sample["displays"][0]["main"]
        and len(sample["framebuffers"]) == 1
        and sample["framebuffers"][0]["class"] == "VMwareFramebuffer"
        and sample["displays"][0]["framebuffer"] == sample["framebuffers"][0]["id"],
        "显示管线实验仅适用于单个 VMware 主屏",
    )
    return sample["displays"][0]


class DisplayStudy:
    def __init__(self, g, s, base, folder, info):
        self.g, self.s, self.info = g, s, info
        self.tools = base + "/display-probes"
        s.mkdir(self.tools, 0o700)
        info["tools"] = build_probes(g, s, self.tools, folder)
        self.probe = route_diagnostic(g, s, self.tools, info)
        src = ROOT / "guest-metal/DisplayOpen.c"
        remote = self.tools + "/DisplayOpen.c"
        s.put(str(src), remote)
        check(
            g.read("/usr/bin/shasum", "-a", "256", remote).split()[0] == digest(src),
            "校准源码未正确传输",
        )
        self.opener = self.tools + "/display-open"
        g.read(
            "/usr/bin/xcrun",
            "clang",
            "-arch",
            "x86_64",
            "-Wall",
            "-Wextra",
            "-Werror",
            remote,
            "-framework",
            "CoreFoundation",
            "-framework",
            "IOKit",
            "-o",
            self.opener,
        )
        info["tools"]["display-open"] = g.read("/usr/bin/shasum", "-a", "256", self.opener).split()[
            0
        ]
        info["sources"][src.name] = digest(src)
        info["resolution_sha256"] = g.read("/usr/bin/shasum", "-a", "256", RESOLUTION).split()[0]
        info["baseline"] = aqua(g, s, self.tools, "initial")
        display = main_display(info["baseline"])
        check(not display["gpu"] and not info["baseline"]["devices"], "主屏已有可用的系统 GPU")
        self.initial = display["width"], display["height"]
        self.alternate = (2048, 1280) if self.initial != (2048, 1280) else (1920, 1200)
        info["samples"] = {}
        info["transitions"] = []
        info["ws_identity"] = g.read("/bin/ps", "-p", info["ws"], "-o", "pid=,uid=,comm=")
        check(info["ws_identity"].endswith("/WindowServer"), "图形服务身份不符")
        self.start = g.read("/bin/date", "+%Y-%m-%d %H:%M:%S")

    def sample(self, phase, capture, renew, read):
        renew()
        display = aqua(self.g, self.s, self.tools, phase)
        with capture() as image:
            size = list(image.size)
        route = self.probe()
        ws = self.g.read("/usr/bin/pgrep", "-x", "WindowServer")
        check(ws == self.info["ws"], "显示测量期间图形会话重启")
        self.info["samples"][phase] = {"aqua": display, "vix": size, "route": route, "ws": ws}
        snap = read(phase)
        print(
            phase,
            size,
            "请求和属性记录",
            snap["events"],
            "显示管线尝试",
            snap["pipe_attempts"],
            flush=True,
        )

    def resize(self, dimensions):
        rc, out, err = self.g.execute(
            [RESOLUTION, *map(str, dimensions)], allow_failure=True, timeout=8
        )
        self.info["transitions"].append(
            {"size": list(dimensions), "status": rc, "result": out + err}
        )
        check(rc == 0, "VMware Tools 切换分辨率失败")
        time.sleep(0.9)

    def before_render(self, capture, renew, read):
        self.sample("active", capture, renew, read)
        try:
            self.resize(self.alternate)
            self.sample("resized", capture, renew, read)
        finally:
            self.resize(self.initial)
        self.sample("restored", capture, renew, read)

    def after_render(self, entry, capture, renew, read):
        self.sample("rendered", capture, renew, read)
        self.info["explicit"] = json.loads(self.g.read(self.opener, str(entry)))
        read("calibrated")

    def finish(self):
        self.info["final"] = aqua(self.g, self.s, self.tools, "final")
        rule = '(process == "WindowServer" OR process == "kernel") AND eventMessage CONTAINS "JKIOGPU.bundle"'
        status, out, _ = self.g.execute(
            [
                "/usr/bin/log",
                "show",
                "--style",
                "compact",
                "--start",
                self.start,
                "--predicate",
                rule,
            ],
            admin=True,
            allow_failure=True,
            timeout=25,
        )
        self.info["log_status"] = status
        ws = self.info["ws"]
        self.info["events"] = [
            x for x in out.splitlines() if f"WindowServer({ws})" in x or f"WindowServer[{ws}:" in x
        ][:40]


def verify_study(run, folder, rendering):
    entry = run["node"]["IORegistryEntryID"]
    ws = int(run["ws"])
    probe = run["explicit"]
    pid = probe["pid"]
    check(
        run["log_status"] == 0
        and run["ws_identity"].split()[:2] == [str(ws), "88"]
        and run["ws_identity"].endswith("/WindowServer"),
        "日志或图形进程身份不符",
    )
    check(
        pid not in (ws, rendering["producer"], rendering["app"]["pid"])
        and probe["entry"] == entry
        and probe["property_mask"] == 11,
        "校准进程或设备属性不符",
    )
    baseline = main_display(run["baseline"])
    check(
        run["baseline"]["framebuffers"] == run["final"]["framebuffers"]
        and run["baseline"]["displays"] == run["final"]["displays"]
        and run["baseline"]["devices"] == run["final"]["devices"],
        "撤销后未恢复初始显示状态",
    )
    initial = [baseline["width"], baseline["height"]]
    changes = run["transitions"]
    check(
        len(changes) == 2
        and all(x["status"] == 0 for x in changes)
        and changes[0]["size"] != initial
        and changes[1]["size"] == initial,
        "模式切换或恢复失败",
    )
    primary = []
    for key in ("active", "resized", "restored", "rendered"):
        sample = run["samples"][key]
        display = main_display(sample["aqua"])
        route = sample["route"]
        linked = display_link(sample["aqua"], entry)
        if run.get("pci"):
            (device,) = [a for a in sample["aqua"]["accelerators"] if a["id"] == entry]
            common = sample["aqua"]["framebuffers"][0]["path"].removesuffix(
                "/VMwareGfx/VMwareFramebuffer"
            )
            check(
                device["parent"] == rendering["pci"]["pci"]
                and device["path"] == common + "/JKVgpuPublished",
                "主屏与发布节点没有共用同一显示控制器",
            )
        size = changes[0]["size"] if key == "resized" else initial
        check(
            [display["width"], display["height"]] == sample["vix"] == size
            and sample["ws"] == run["ws"]
            and linked["framebuffer"] == route["framebuffer"] == baseline["framebuffer"]
            and display["id"] == route["display"] == baseline["id"]
            and route["default"]["registry"] == route["iokit"]["entry"] == entry
            and route["default"]["port"] == route["iokit"]["port"] != 0
            and sample["aqua"]["default"]["id"] == entry,
            "屏幕像素尺寸、端口或设备身份不符",
        )
        primary.append(
            {
                "phase": key,
                "display_device": display["gpu"].get("id", 0),
                "cg_device": route["current"],
                "screen_entry": route["screen"]["entry"],
            }
        )
    history = run["access"]
    counts = {}
    for phase in PHASES:
        snap = history[phase]
        validate_access(
            snap, entry, SYSTEM_MODES["serve-pci" if run.get("pci") else "serve-display"]
        )
        check(snap["pending"] == snap["dropped"] == 0, "存在未完成或丢失的记录，无法判定显示请求")
        now = {
            tuple(r[k] for k in ("pid", "kind", "key", "result")): (r["first"], r["count"])
            for r in snap["rows"]
        }
        check(
            all(
                k in now and now[k][0] == first and now[k][1] >= n
                for k, (first, n) in counts.items()
            ),
            "设备访问统计回退或重置",
        )
        counts = now
    natural = history["rendered"]
    final = history["before_close"]
    check(not any(r["pid"] == pid for r in natural["rows"]), "主动校准混入自然访问区间")
    calibrated = [r for r in history["calibrated"]["rows"] if r["pid"] == pid]
    check(
        len(calibrated) == 8
        and all(r["count"] == 1 and r["first"] > natural["events"] for r in calibrated)
        and calibrated == [r for r in final["rows"] if r["pid"] == pid],
        "校准记录不完整或存在额外请求",
    )
    check(
        [x["type"] for x in probe["opens"]] == [4, 5] and probe["opens"][1]["result"] == 0,
        "无法核对两个已知类型",
    )
    for item in probe["opens"]:
        check(
            item["handle"] == int(item["result"] == 0)
            and sum(
                r["count"]
                for r in calibrated
                if r["kind"] == 1 and r["key"] == item["type"] and r["result"] == item["result"]
            )
            == 1,
            "已知请求与驱动回执不相符",
        )
    check(
        {r["key"]: r["result"] for r in calibrated if r["kind"] == 2}
        == {k: int(bool(probe["property_mask"] & (1 << (k - 1)))) for k in KEYS},
        "校准属性与驱动返回值不符",
    )
    for client in (rendering["producer"], rendering["app"]["pid"]):
        check(
            any(
                r["pid"] == client and r["kind"] == 1 and r["key"] == 5 and not r["result"]
                for r in natural["rows"]
            ),
            "未看到渲染进程成功打开类型 5",
        )
    window = [r for r in final["rows"] if r["pid"] == ws]
    queues = [
        fields(x, b"SYSTEM_QUEUE")
        for x in (folder / "provider.txt").read_bytes().splitlines()
        if x.startswith(b"SYSTEM_QUEUE ")
    ]
    return {
        "entry": entry,
        "ws": ws,
        "before_probe": natural["events"],
        "calibration_pid": pid,
        "observed_type4": final["pipe_attempts"] - 1,
        "window_server_properties": [
            KEYS[r["key"]] for r in window if r["kind"] == 2 and r["result"]
        ],
        "window_server_opens": [r for r in window if r["kind"] == 1],
        "window_server_queues": [r for r in queues if r["client"] == ws],
        "type5_pids": sorted(
            {
                r["pid"]
                for r in natural["rows"]
                if r["kind"] == 1 and r["key"] == 5 and not r["result"]
            }
        ),
        "loader_rejection": any(
            "library_validation_failure" in x and f"WindowServer({ws})" in x for x in run["events"]
        ),
        "primary": primary,
    }
