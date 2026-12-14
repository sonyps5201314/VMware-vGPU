"""单独测量临时加速器的附加、系统匹配、Metal 枚举和窗口回收。"""

import argparse
import getpass
import json
import plistlib
import re
import shlex
import subprocess
import time
from contextlib import contextmanager
from datetime import datetime

from client_test import HOST
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_driver import Guest, driver_config, staging, write
from tahoe_metal import (
    CATALOG_HEADER,
    REV,
    WRAPPERS,
    build,
    counters,
    validate,
)
from tahoe_multiplex import fields, owners
from tahoe_probe import preflight
from tahoe_provider import app_run
from tahoe_ssh import command, guest_info, session
from vmnet_metal import package, select_peer

MODES = {"attach": 0x4A4B1000, "iokit": 0x4A4B1001, "display": 0x4A4B1003}
PCI_MODES = {"pci-display": 0x4A4B1005}
DEFERRED = {"stage-metal": 0x4A4B1009, "rematch-metal": 0x4A4B100A, "control-metal": 0x4A4B100B}
SYSTEM_MODES = {
    **DEFERRED,
    "trial": 0x4A4B1002,
    "trial-display": 0x4A4B1004,
    "serve-display": 0x4A4B1004,
    "serve-pci": 0x4A4B1006,
    "serve-pipe": 0x4A4B1007,
    "serve-surfaces": 0x4A4B1008,
}
PUBLIC = "JKVgpuPublished"


def build_probes(g, s, base, folder):
    src = ROOT / "guest-metal"
    for path in (src / "CatalogControl.c", CATALOG_HEADER, src / "Discovery.m"):
        name = base + "/" + path.name
        s.put(str(path), name)
        check(
            g.read("/usr/bin/shasum", "-a", "256", name).split()[0] == digest(path),
            "控制或枚举源码传输失败",
        )
    result = {}
    for source, output, extra in [
        ("CatalogControl.c", "catalog-control", []),
        (
            "Discovery.m",
            "metal-discovery",
            [
                "-fobjc-arc",
                "-framework",
                "Foundation",
                "-framework",
                "Metal",
                "-framework",
                "CoreGraphics",
            ],
        ),
    ]:
        exe = base + "/" + output
        g.read(
            "/usr/bin/xcrun",
            "clang",
            "-arch",
            "x86_64",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wno-deprecated-declarations",
            base + "/" + source,
            "-framework",
            "IOKit",
            *extra,
            "-o",
            exe,
        )
        s.get(exe, str(folder / output))
        result[output] = digest(folder / output)
        check(
            result[output] == g.read("/usr/bin/shasum", "-a", "256", exe).split()[0],
            "控制程序摘要不同",
        )
    symbols = g.read("/usr/bin/xcrun", "nm", "-u", base + "/metal-discovery")
    check(
        all(
            name in symbols
            for name in (
                "_MTLCopyAllDevices",
                "_MTLCreateSystemDefaultDevice",
                "_MTLCopyAllDevicesWithObserver",
                "_CGDirectDisplayCopyCurrentMetalDevice",
                "_IOAccelFindAccelerator",
            )
        )
        and not any(x in symbols for x in ("_IOServiceOpen", "_dlopen", "_dlsym", "_socket")),
        "枚举对照程序应独立于自研插件和传输",
    )
    return result


def exposed(g):
    data = command(g.ssh, ["/usr/sbin/ioreg", "-a", "-r", "-c", PUBLIC, "-d", "1"])
    rows = plistlib.loads(data) if data.strip() else []
    return [
        {
            k: row.get(k)
            for k in (
                "IOObjectClass",
                "IORegistryEntryID",
                "IOProviderClass",
                "JKMetalBackend",
                "JKPublicationMode",
                "IOMatchCategory",
                "MetalPluginName",
                "MetalPluginClassName",
                "JKWindowABI",
                "JKWindowSize",
            )
        }
        for row in rows
    ]


def graphics_controls(g):
    raw = command(g.ssh, ["/usr/sbin/ioreg", "-a", "-r", "-c", "JKVgpuDeviceControl", "-d", "1"])
    rows = plistlib.loads(raw) if raw.strip() else []
    return [
        {
            k: r.get(k)
            for k in (
                "IOObjectClass",
                "IOProviderClass",
                "IORegistryEntryID",
                "JKFramebufferID",
                "JKAcceleratorID",
                "JKInitFlags",
                "IOMatchCategory",
            )
        }
        for r in rows
    ]


def wait_node(g, mode, *, retiring=None):
    limit = time.monotonic() + 6
    while True:
        present = exposed(g)
        if not present and not mode:
            remaining = graphics_controls(g)
            if not remaining or (
                retiring and len(remaining) == 1 and remaining[0]["JKAcceleratorID"] == retiring
            ):
                return None
        if present and mode:
            check(len(present) == 1 and present[0]["IOObjectClass"] == PUBLIC, "临时设备不唯一")
            item = present[0]
            pci = mode in ("pci-display", "serve-pci", "serve-pipe", "serve-surfaces", *DEFERRED)
            check(
                item["JKPublicationMode"] == (MODES | PCI_MODES | SYSTEM_MODES)[mode]
                and item["IOProviderClass"] == ("IOPCIDevice" if pci else "JKVgpuMetal")
                and (
                    item["JKMetalBackend"] == g.registry("JKVgpuMetal")["entry"]
                    if pci
                    else item["JKMetalBackend"] is None
                )
                and item["JKWindowABI"] == 1
                and item["JKWindowSize"] == 393216
                and item["IOMatchCategory"] == "IOAccelerator",
                "临时设备属性错误",
            )
            keys = (item["MetalPluginName"], item["MetalPluginClassName"])
            expected = ("JKIOGPU", "JKIOGPUDevice") if mode in SYSTEM_MODES else (None, None)
            check(
                keys == expected or (mode in DEFERRED and keys == (None, None)),
                "系统插件配置不符合模式",
            )
            if mode == "control-metal":
                (control,) = graphics_controls(g)
                check(
                    control["IOObjectClass"] == control["IOMatchCategory"] == "JKVgpuDeviceControl"
                    and control["IOProviderClass"] == "IOPCIDevice"
                    and control["JKAcceleratorID"] == item["IORegistryEntryID"]
                    and control["JKFramebufferID"]
                    and control["IORegistryEntryID"],
                    "图形设备控制服务与本次发布不匹配",
                )
            return item
        check(time.monotonic() < limit, "临时节点未出现或未回收")
        time.sleep(0.1)


def validate_access(report, entry, mode):
    def unsigned(obj, keys):
        return all(type(obj.get(k)) is int and 0 <= obj[k] < 2**32 for k in keys)

    check(
        unsigned(report, ("version", "mode", "events", "dropped", "pending", "pipe_attempts"))
        and report["version"] == 1
        and report["mode"] == mode
        and type(report.get("entry")) is int
        and report["entry"] == entry
        and isinstance(report.get("rows"), list)
        and len(report["rows"]) <= 512,
        "目录请求记录版本或设备归属不符",
    )
    total, pipes, previous = 0, 0, 0
    unique = set()
    for row in report["rows"]:
        check(unsigned(row, ("pid", "kind", "key", "result", "first", "count")), "目录记录字段错误")
        key = tuple(row[k] for k in ("pid", "kind", "key", "result"))
        check(
            key not in unique
            and (
                row["kind"] in (1, 2)
                or (row["kind"] in (27, 28) and row["key"] > 0
                    and mode in (DEFERRED["rematch-metal"], DEFERRED["control-metal"]))
                or (
                    row["kind"] in (17, 18, 19, 20, 21, 22, 23, 24, 25, 26)
                    and mode == DEFERRED["control-metal"]
                )
                or (
                    row["kind"] in (3, 4, 5, 6, 11, 12, 13, 14, 15, 16)
                    and mode
                    in (
                        SYSTEM_MODES["serve-pipe"],
                        SYSTEM_MODES["serve-surfaces"],
                        *DEFERRED.values(),
                    )
                )
                or (
                    row["kind"] in (7, 8, 9, 10)
                    and mode in (SYSTEM_MODES["serve-surfaces"], *DEFERRED.values())
                )
            )
            and (
                row["kind"] != 10
                or (1 <= row["key"] <= 6 and (row["result"] != 0 or row["key"] == 6))
            )
            and (row["kind"] != 2 or (1 <= row["key"] <= 6 and row["result"] in (0, 1)))
            and (row["kind"] != 5 or (row["key"] in (264, 280) and row["result"] < 512))
            and (row["kind"] != 11 or row["key"] in (5, 6, 7))
            and (row["kind"] != 12 or (row["key"] <= 131072 and row["result"] <= 3))
            and (row["kind"] != 13 or row["key"] in (0, 1, 2))
            and (row["kind"] != 14 or row["key"] in (0, 1))
            and (row["kind"] != 16 or (row["key"] in (0, 1) and row["result"] in (0, 1)))
            and (row["kind"] != 21 or row["key"] in (8, 11))
            and (row["kind"] != 22 or row["key"] in (0, 1))
            and (row["kind"] != 25 or row["key"] == 1)
            and (row["kind"] != 26 or (row["key"] in (0, 1) and not row["result"]))
            and (row["kind"] != 24 or (row["key"] > 0 and row["result"] > 0))
            and (
                row["kind"] != 15
                or (
                    row["key"] <= 3 * 131072
                    and row["result"] <= 65535
                    and bool(row["key"]) == bool(row["result"])
                )
            )
            and 0 < row["count"] <= report["events"]
            and row["first"] <= total + 1
            and previous < row["first"] <= report["events"],
            "目录请求的种类、顺序或计数不符",
        )
        unique.add(key)
        previous = row["first"]
        total += row["count"]
        if row["kind"] == 1 and row["key"] == 4:
            pipes += row["count"]
    check(
        total + report["dropped"] == report["events"]
        and pipes <= report["pipe_attempts"] <= pipes + report["dropped"] + report["pending"],
        "显示管线请求与明细合计不符",
    )


@contextmanager
def publication(g, base, mode, state, *, observe=False):
    check(not exposed(g), "已有其他进程持有临时节点")
    args = ["/usr/bin/sudo", "-k", "-S", "-p", "", base + "/catalog-control", mode]
    src, out, err = g.ssh.exec_command(shlex.join(args), timeout=18)
    try:
        src.write(g.login + "\n")
        src.flush()
        first = out.readline().strip()
        if not first:
            raise RuntimeError("控制连接未开启 " + err.read(384).decode(errors="replace"))
        state["lease"] = fields(first.encode(), b"CATALOG_OPEN")
        expected = (MODES | PCI_MODES | SYSTEM_MODES)[mode]
        check(state["lease"]["mode"] == expected, "控制连接模式错误")
        state["node"] = wait_node(g, mode)
        print(mode, state["node"], flush=True)
        entry = state["node"]["IORegistryEntryID"]

        def access(label):
            src.write(b"S")
            src.flush()
            report = json.loads(out.readline())
            validate_access(report, entry, expected)
            history = state.setdefault("access", {})
            check(label not in history, "重复的目录记录阶段")
            history[label] = report
            return report

        if observe:
            access("published")
        if mode in ("serve-display", "serve-pci", "serve-pipe", "serve-surfaces", *DEFERRED):

            def renew():
                src.write(b"P")
                src.flush()
                check(out.readline().strip() == "CATALOG_ACTIVE", "主屏设备发布已停止")

            renew()
            if mode in DEFERRED:

                def activate():
                    src.write(b"A")
                    src.flush()
                    line = out.readline().strip()
                    code = fields(line.encode(), b"CATALOG_ACTIVATE")["status"]
                    if not code:
                        active = wait_node(g, mode)
                        check(
                            active["IORegistryEntryID"] == entry
                            and active["MetalPluginName"] == "JKIOGPU",
                            "激活未保留显示节点",
                        )
                        state["active_node"] = active
                    return code

                yield entry, renew, access, activate
            else:
                yield (entry, renew, access) if observe else (entry, renew)
        else:
            yield (entry, access) if observe else entry
        if observe:
            access("before_close")
        src.write(b"Q\n")
        src.flush()
        check(
            out.readline().strip() == "CATALOG_CLOSED status=0"
            and out.channel.recv_exit_status() == 0,
            "关闭临时设备失败",
        )
        wait_node(g, None)
        state["withdrawn"] = True
    finally:
        src.close()
        out.channel.close()


@contextmanager
def observer(g, base):
    src, out, _err = g.ssh.exec_command(
        shlex.join([base + "/metal-discovery", "--watch"]), timeout=15
    )

    def read():
        line = out.readline()
        check(line, "系统设备观察程序提前退出")
        return json.loads(line)

    def sample():
        src.write(b"S")
        src.flush()
        return read()

    try:
        yield read(), sample
        src.write(b"Q")
        src.flush()
        check(out.channel.recv_exit_status() == 0, "设备观察程序未正常关闭")
    finally:
        src.close()
        out.channel.close()


def aqua(g, s, base, label):
    app = base + f"/{label}.app"
    for d in [app, app + "/Contents", app + "/Contents/MacOS"]:
        s.mkdir(d, 0o700)
    info = {
        "CFBundleIdentifier": "local.jk.Discovery",
        "CFBundleExecutable": "metal-discovery",
        "CFBundleName": "GPU Discovery",
        "CFBundleVersion": "1",
        "CFBundlePackageType": "APPL",
        "LSUIElement": True,
    }
    with s.open(app + "/Contents/Info.plist", "wx") as stream:
        stream.write(plistlib.dumps(info))
    g.read("/bin/ln", base + "/metal-discovery", app + "/Contents/MacOS/metal-discovery")
    log = base + "/" + label + ".json"
    with s.open(log, "wx"):
        pass
    # 短进程可能在 open -W 安装 kevent 前退出。等待本次独占文件的完整输出，再核对进程退出。
    g.read("/usr/bin/open", "-g", "-n", "--stdout", log, app)
    deadline = time.monotonic() + 45
    result = None
    data = b""
    while time.monotonic() < deadline:
        if result is None:
            with s.open(log, "rb") as f:
                data = f.read(65536)
            if data.endswith(b"\n"):
                result = json.loads(data)
                check(isinstance(result.get("pid"), int) and result["pid"] > 1, "枚举进程编号错误")
        if result is not None:
            rc, out, err = g.execute(
                ["/bin/ps", "-p", str(result["pid"]), "-o", "pid="], allow_failure=True
            )
            if rc == 1 and not out.strip() and not err:
                return result
            check(rc == 0 and not err, "无法核对枚举进程的退出状态")
        time.sleep(0.05)
    if result is None:
        raise TimeoutError(f"{label} 未收到完整枚举结果，已收到 {len(data)} 字节")
    raise TimeoutError(f"{label} 枚举已完成，进程 {result['pid']} 尚未退出")


@contextmanager
def backend(g, cfg, root, node, folder, state, *, slots=2, foreground=False, control=None):
    check(not owners(g.ssh), "已有窗口客户端")
    check(1 <= slots <= 4, "并行数超出范围")
    args = (
        ["/usr/bin/nc", "-U", control]
        if control
        else [root + "/gpu-provider", cfg["peer"], cfg["host_ip"], str(slots), "--live"]
    )
    src, out, err = g.ssh.exec_command(shlex.join(args), timeout=9 if control else 55)
    stream, other = (out, err) if control else (err, out)
    proc = None
    with (folder / "host.log").open("xb") as diag, (folder / "provider.log").open("xb") as log:
        try:
            hello = stream.readline().encode()
            log.write(hello)
            if not hello and control:
                raise RuntimeError(f"系统服务没有返回端点 {other.read(256)!r}")
            peer = select_peer(hello.strip(), cfg)
            out.channel.settimeout(55)
            proc = subprocess.Popen(
                [HOST, "36", "--vmnet-live", str(slots), cfg["host_ip"], peer],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=diag,
                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if foreground else 0,
            )
            line = stream.readline().encode()
            log.write(line)
            ready = fields(line, b"MUX_READY")
            check(
                ready["entry"] == node["entry"]
                and ready["slots"] == slots
                and ("prelogin" not in state or ready["type"] == 0x4A4B2001)
                and len(owners(g.ssh)) == 1,
                "后端窗口没有正确建立",
            )
            state.update(ready=ready, windows_pid=proc.pid)

            def next_event(tag):
                event = stream.readline().encode()
                log.write(event)
                log.flush()
                return fields(event, tag)

            watcher_bytes = b""

            def monitor():
                nonlocal watcher_bytes
                check(proc.poll() is None and not out.channel.exit_status_ready(), "后端提前退出")
                pending = out.channel.recv_ready if control else out.channel.recv_stderr_ready
                receive = out.channel.recv if control else out.channel.recv_stderr
                while pending():
                    block = receive(65536)
                    log.write(block)
                    log.flush()
                    print(block.decode(errors="replace"), end="", flush=True)
                    if "prelogin" in state and "transaction_enable" not in state:
                        lines = (watcher_bytes + block).split(b"\n")
                        watcher_bytes = lines.pop()
                        for line in lines:
                            if line.startswith((b"MUX_DISCONNECT ", b"MUX_REJECT ")):
                                tag = line.split(b" ", 1)[0]
                                state["startup_failure"] = tag.decode("ascii")
                                state["startup_disconnect"] = fields(line, tag)
                                raise RuntimeError("登录期间客户端提前断开，停止本轮发布并保留记录")

            if control:
                launched = next_event(b"SYSTEM_READY")
                job = state["launchd"]
                check(
                    launched
                    == {"pid": ready["pid"], "owner": job["owner"], "display": job["display_uid"]},
                    "启动用户或显示用户不符",
                )
                job["process"] = launched
            normal = False
            try:
                yield monitor if foreground else next_event
                normal = True
            finally:
                # 登录阶段提前结束时也要等待窗口释放，再解除加速器的发布。
                if normal or "prelogin" in state:
                    src.write(b"Q")
                    src.flush()
                    if foreground:
                        out.channel.settimeout(30 if "prelogin" in state else None)
                    log.write(stream.read())
                    log.flush()
                    check(
                        not other.read()
                        and out.channel.recv_exit_status() == 0
                        and proc.wait(timeout=15) == 0,
                        "退出服务失败",
                    )
        finally:
            src.close()
            out.channel.close()
            if proc and proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    check(not owners(g.ssh), "服务退出后仍有驱动客户端")
    state["host_sha256"] = digest(folder / "host.log")
    state["provider_sha256"] = digest(folder / "provider.log")
    state["stop"] = counters(folder / "provider.log", "LIVE_STOP")
    check(state["stop"] == counters(folder / "host.log", "LIVE_STOP"), "结束计数不同")


def check_drawing(folder, entry, parent):
    client = folder / "client.log"
    provider = folder / "provider.log"
    proc = counters(client, "METAL_APP")
    text = client.read_bytes()
    check(
        b"METAL_MISSING " not in text
        and b"METAL_LIMITS_ERROR" not in text
        and text.count(b"METAL_LIMITS_OK\n") == 1
        and b"METAL_FEATURE_PROFILE value=10002\n" in text
        and text.index(b"METAL_LIMITS_BEGIN ")
        < text.index(b"METAL_LIMITS_OK\n")
        < text.index(b"METAL_DEVICE ")
        and text.count(b"METAL_WORK_DONE\n") == 1
        and re.findall(rb"^METAL_(?:AUTOCLOSE|EXIT_CLOSE) commands=(\d+)$", text, re.MULTILINE)
        == [b"1327"],
        "设备限制或收尾校验未通过",
    )
    check(
        counters(client, "METAL_PORT") == {"entry": entry, "api": entry}
        and counters(client, "METAL_IOGPU") == {"entry": entry, "initialized": 1}
        and counters(client, "METAL_POOLED") == {"entry": entry, "parent": parent}
        and counters(client, "METAL_PROVIDER") == {"entry": parent},
        "系统端口与后端不匹配",
    )
    begin = counters(provider, "MUX_ACTIVE")
    end = counters(provider, "MUX_DONE")
    check(begin["client"] == end["client"] == proc["pid"] and begin["seed"] == 36, "应用会话不一致")
    raw = (folder / "host.log").read_bytes().splitlines()
    trace = [l.split(b" ", 2)[2] for l in raw if l.startswith(b"MUX_TRACE slot=1 ")]
    check(len(trace) == 5, "宿主计数缺失")
    drawing = folder / "draw"
    drawing.mkdir()
    (drawing / "host.log").write_bytes(b"\n".join(trace) + b"\n")
    (drawing / "client.log").write_bytes(client.read_bytes())
    q = validate(drawing, "pooled")
    baseline = json.loads((ROOT / "evidence/2026-12-13/multiplex/multiplex.json").read_bytes())[
        "reference"
    ]["transport"]
    check(
        f"METAL_IOSURFACE sha256={baseline['texture_sha256']}".encode() in client.read_bytes()
        and any(
            l.startswith(b"LIVE_STREAM token=1 ")
            and baseline["batch"]["expanded_sha256"].encode() in l
            for l in raw
        )
        and q["host"]["submits"] == 1327
        and q["host"]["draws"] == 512
        and q["metal_device"]["device"]["id"] == entry,
        "图形输出或设备身份变化",
    )
    return {
        "queue": q,
        "start": begin,
        "end": end,
        "client_sha256": digest(client),
        "init_limits": True,
        "feature_profile": 10002,
        "expanded_sha256": baseline["batch"]["expanded_sha256"],
        "iosurface_sha256": baseline["texture_sha256"],
    }


def display_link(snapshot, entry):
    frames = snapshot["framebuffers"]
    main = [d for d in snapshot["displays"] if d["main"]]
    found = [item for item in snapshot["accelerators"] if item["class"] == PUBLIC]
    check(
        snapshot["display_status"] == 0
        and len(frames) == len(main) == len(found) == 1
        and frames[0]["class"] == "VMwareFramebuffer"
        and main[0]["framebuffer"] == frames[0]["id"]
        and found[0]["id"] == entry,
        "无法唯一确认主屏 framebuffer 和项目加速器",
    )
    fb = frames[0]
    check(
        fb.get("IOAccelTypes") == found[0]["path"]
        and fb.get("IOAccelIndex") == found[0].get("IOAccelIndex") == 0
        and fb["lookup"] == {"status": 0, "index": 0, "accelerator": entry},
        "IOKit 无法从主显示器解析到本次发布的加速器",
    )
    return {"screen": main[0]["id"], "framebuffer": fb["id"], "accelerator": entry, "index": 0}


def trial(g, s, cfg, root, binaries, base, folder, node, mode):
    folder.mkdir()
    state = {"mode": mode, "ws_before": g.read("/usr/bin/pgrep", "-x", "WindowServer")}
    check(mode in MODES, "未知的目录控制模式")
    app = package(
        g.ssh,
        s,
        root,
        binaries,
        provider=True,
        native_base=True,
        seed=36,
        offscreen=True,
        publication=MODES[mode],
        check_limits=True,
    )
    with backend(g, cfg, root, node, folder, state), observer(g, base) as (before, sample):
        state["before"] = before
        with publication(g, base, mode, state) as entry:
            time.sleep(0.4)
            state["during"] = sample()
            state["aqua"] = aqua(g, s, base, "aqua-" + mode)
            print("桌面枚举", state["aqua"], flush=True)
            write(folder / "progress.json", state)
            app_run(g.ssh, s, app, 1, folder, lambda: None)
        time.sleep(0.5)
        state["after"] = sample()
    state["ws_after"] = g.read("/usr/bin/pgrep", "-x", "WindowServer")
    write(folder / "progress.json", state)
    check(state["ws_before"] == state["ws_after"], "WindowServer 已重启")
    check(
        state["aqua"]["display_status"] == 0
        and state["aqua"]["displays"]
        and state["before"]["pid"] == state["after"]["pid"] != state["aqua"]["pid"],
        "系统枚举需覆盖独立桌面应用和长期观察者",
    )
    for key in ("before", "during", "aqua", "after"):
        snapshot = state[key]
        found = [item for item in snapshot["accelerators"] if item["class"] == PUBLIC]
        if mode != "attach" and key in ("during", "aqua"):
            check(
                len(found) == 1 and found[0]["id"] == entry and found[0]["parent"] == node["entry"],
                "公开匹配没有找到正确的节点",
            )
        else:
            check(not found, "不应有已发布节点")
        if mode == "display" and key in ("during", "aqua"):
            check(
                display_link(snapshot, entry) == counters(folder / "client.log", "METAL_DISPLAY"),
                "绘制应用和独立程序未使用同一主屏端口",
            )
        else:
            check(
                snapshot["framebuffers"] == state["before"]["framebuffers"],
                "显示关联发生意外变化",
            )
    history = [e["event"] for e in state["after"]["events"] if e["id"] == entry]
    check(("match" in history) == (mode != "attach") and "terminated" in history, "设备通知不完整")
    state["drawing"] = check_drawing(folder, entry, node["entry"])
    write(folder / "passed.json", state)
    return state


def verify(g, s, cfg, folder, report):
    name, bundle, _, target, _ = driver_config("catalog")
    status = g.observe(s, name, bundle, target)
    check(
        status["loaded"] == status["aux"] == target["uuid"] and status["package"] == target,
        "请先核对 JKVgpuCatalog 的安装与启动状态",
    )
    node = g.registry("JKVgpuMetal")
    catalog = g.registry(name)
    check(
        node["parent"] == catalog["parent"] and not exposed(g) and not owners(g.ssh),
        "控制器与已有设备状态不符",
    )
    report.update(driver=status, backend=node, catalog=catalog)
    with staging(g.ssh, s) as base:
        report["checker"] = build_probes(g, s, base, folder)
        rc, _, err = g.execute([base + "/catalog-control", "attach"], allow_failure=True)
        check(rc == 4 and "privileged=1" in err and not exposed(g), "非管理员控制连接未被拒绝")
        report["unprivileged"] = err.strip()
        rc, _, _ = g.execute([base + "/catalog-control", "metal"], allow_failure=True)
        check(rc == 2 and not exposed(g), "验收工具不应暴露全局插件安装入口")
        report["initial"] = aqua(g, s, base, "initial")
        with staging(g.ssh, s) as build_root:
            # 构建辅助函数只写入自己的目录，退出时由 staging 清理。
            exe, binaries, plugin = build(g.ssh, s, build_root, folder)
            report.update(
                binaries=binaries, plugin=plugin, build_log_sha256=digest(folder / "make.log")
            )
            root = exe.rsplit("/", 1)[0]
            for mode in MODES:
                report[mode] = trial(g, s, cfg, root, binaries, base, folder / mode, node, mode)
                check(
                    not exposed(g) and not owners(g.ssh) and g.boot() == status["boot"],
                    "临时设备未回收或系统启动会话发生变化",
                )
                write(folder / "progress.json", report)
        report["final"] = aqua(g, s, base, "final")
    check(
        len({report[mode]["node"]["IORegistryEntryID"] for mode in MODES}) == len(MODES)
        and report["initial"]["framebuffers"] == report["final"]["framebuffers"]
        and report["initial"]["displays"] == report["final"]["displays"]
        and report["initial"]["devices"] == report["final"]["devices"]
        and g.registry(name) == catalog
        and g.registry("JKVgpuMetal") == node,
        "临时设备退出后的状态变化",
    )
    check(g.observe(s, name, bundle, target) == status, "内核扩展状态发生变化")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    args = parser.parse_args()
    cfg = preflight(require_media=False)
    folder = CACHE / datetime.now().strftime("tahoe-catalog-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    login = getpass.getpass("Tahoe local account: ")
    with session(cfg, args.user, args.host_key, login=login) as ssh, ssh.open_sftp() as s:
        report = {
            "revision": subprocess.check_output(
                ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
            ).strip(),
            "clean_checkout": not subprocess.check_output(
                ["git", "status", "--porcelain"], cwd=ROOT
            ).strip(),
            "reims_revision": REV,
            "guest": guest_info(ssh),
            "host_sha256": digest(HOST),
            "vmx_pids": cfg["vmx_pids"],
            "sources": {
                name: digest(ROOT / "guest-metal" / name)
                for name in (*WRAPPERS, "Discovery.m", "CatalogControl.c")
            },
            "catalog_header": digest(CATALOG_HEADER),
        }
        verify(Guest(ssh, login), s, cfg, folder, report)
    check(
        preflight(require_media=False) == cfg and digest(HOST) == report["host_sha256"],
        "网卡、进程、磁盘链或后端程序改变",
    )
    write(folder / "passed.json", report)
    print("IOKit 匹配、设备能力初始化、端口绘制与撤销验收通过", folder)
