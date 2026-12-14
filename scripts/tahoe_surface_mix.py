"""通过系统默认设备合成 XPC 生产者的两张 IOSurface，核对 VIX、GPU 回读和输入更新。"""

import argparse
import getpass
import hashlib
import json
import plistlib
import re
import shlex
import subprocess
import time
from contextlib import nullcontext
from datetime import datetime
from pathlib import Path

import tahoe_boot_display as boot_display
import tahoe_device_queues
from client_test import HOST
from PIL import Image
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import (
    aqua,
    backend,
    build_probes,
    display_link,
    exposed,
    publication,
)
from tahoe_display_pipe import DisplayStudy, verify_study
from tahoe_driver import driver_config, exclusive, staging, write
from tahoe_launchd import activation, verify_process
from tahoe_metal import console_ready, counters
from tahoe_multiplex import fields, owners
from tahoe_probe import preflight
from tahoe_ssh import guest_info
from tahoe_system_metal import existing_build, installed, prepare, route_diagnostic
from vm_screen import screen

W, H = 511, 317
PITCH = 2048
SIZE = PITCH * H
FRAMES = 5


def compile_app(
    g,
    s,
    root,
    folder,
    gpu_producer,
    retry=False,
    multiple=False,
    primary=False,
    dual=False,
    strip=False,
):
    app = root + "/SurfaceMix.app"
    helper = app + "/Contents/XPCServices/SurfaceProducer.xpc"
    record = {}
    for name, dst in [("SurfaceMix", app), ("SurfaceProducer", helper)]:
        if name == "SurfaceProducer":
            s.mkdir(app + "/Contents/XPCServices", 0o700)
        for path in [dst, dst + "/Contents", dst + "/Contents/MacOS"]:
            s.mkdir(path, 0o700)
        info = {
            "CFBundleIdentifier": "local.jk." + name,
            "CFBundleName": name,
            "CFBundleExecutable": name,
            "CFBundleVersion": "1",
            "CFBundlePackageType": "APPL",
        }
        if name == "SurfaceProducer":
            info.update(
                CFBundlePackageType="XPC!",
                XPCService={"ServiceType": "Application", "RunLoopType": "dispatch_main"},
            )
        else:
            info.update(LSUIElement=True)
        with s.open(dst + "/Contents/Info.plist", "wx") as fh:
            fh.write(plistlib.dumps(info))
        src = ROOT / "guest-metal" / (name + ".mm")
        remote = root + "/" + src.name
        s.put(str(src), remote)
        check(
            digest(src) == g.read("/usr/bin/shasum", "-a", "256", remote).split()[0],
            "客体源码摘要不同",
        )
        exe = dst + "/Contents/MacOS/" + name
        frameworks = ["Foundation", "IOSurface"]
        if name == "SurfaceMix":
            frameworks += ["AppKit", "Metal", "QuartzCore", "CoreGraphics"]
        elif gpu_producer:
            frameworks.append("Metal")
        args = [
            "/usr/bin/xcrun",
            "clang++",
            "-std=c++17",
            "-arch",
            "x86_64",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fobjc-arc",
            f"-DMIX_METAL_PRODUCER={int(gpu_producer)}",
            f"-DMIX_RETRY={int(retry)}",
            f"-DMIX_MULTIPLE={int(multiple)}",
            f"-DMIX_PRIMARY={int(primary)}",
            f"-DMIX_DUAL={int(dual)}",
            f"-DMIX_STRIP={int(strip)}",
            remote,
            "-o",
            exe,
        ]
        for fw in frameworks:
            args += ["-framework", fw]
        rc, out, err = g.execute(args, allow_failure=True)
        (folder / (name + "-build.txt")).write_text(out + err, encoding="utf8")
        check(rc == 0, f"{name} 编译失败 {err[:400]}")
        s.get(exe, str(folder / name))
        imports = g.read("/usr/bin/xcrun", "nm", "-u", exe)
        display = name == "SurfaceMix" and primary
        check(
            ("_MTLCreateSystemDefaultDevice" in imports)
            == (not display and (name == "SurfaceMix" or gpu_producer))
            and ("_CGDirectDisplayCopyCurrentMetalDevice" in imports) == display
            and (
                "_IOSurfaceLookupFromXPCObject"
                if name == "SurfaceMix"
                else "_IOSurfaceCreateXPCObject"
            )
            in imports
            and not any(
                t in imports for t in ("_IOServiceOpen", "_dlopen", "_dlsym", "Rgfx", "JKIOGPU")
            ),
            "应用必须走系统图形及表面共享 API",
        )
        record[name] = {
            "src": digest(src),
            "selection": [
                x.split()[-1]
                for x in imports.splitlines()
                if "_CGDirectDisplayCopyCurrentMetalDevice" in x
                or "_MTLCreateSystemDefaultDevice" in x
            ],
            "exe": digest(folder / name),
            "dependencies": g.read("/usr/bin/xcrun", "otool", "-L", exe).splitlines()[1:],
        }
    return app, record


def reference(index):
    w, h = W, H
    center = (110, 254, 254, 254, 396)[index]
    swapped = index >= 3
    image = bytearray()
    for y in range(h):
        for x in range(w):
            tile = (x // 39 + y // 31 + int(swapped)) % 2
            below = (66 if swapped else 18, 105 if tile else 39, 141 if tile else 87)
            distance = (x - center) ** 2 + (y - 158) ** 2
            level = sum(distance < radius * radius for radius in (52, 76, 98))
            image.extend(
                (a * (3 - level) + b * level) // 3
                for a, b in zip(below, (252, 177, 39), strict=True)
            )
    return bytes(image)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def inspect_pixels(folder, rows, text):
    copies = re.findall(
        rb"^LAYER_COPY surface=(\d+) bytes=(\d+) sha256=([0-9a-f]{64})$", text, re.MULTILINE
    )
    regions = re.findall(
        rb"^MIX_FRAME index=(\d+) x=(\d+) y=(\d+) width=(\d+) height=(\d+)$", text, re.MULTILINE
    )
    check(len(rows) == len(regions) == len(copies) == FRAMES, "图层回读、显示或屏幕采样数量不符")
    expected = []
    for i, (meta, region, copy) in enumerate(zip(rows, regions, copies, strict=True)):
        check(
            list(map(int, region)) == [i, *meta["position"]]
            and i == meta["index"]
            and meta["position"][2:] == [W, H],
            "显示和取样区域不同",
        )
        rgb = reference(i)
        bgra = Image.frombytes("RGB", (W, H), rgb).convert("RGBA").tobytes("raw", "BGRA")
        with Image.open(folder / f"{i}.png") as im:
            check(
                im.size == (W, H)
                and im.mode == "RGB"
                and im.tobytes() == rgb
                and meta["sha256"] == sha(rgb),
                f"第 {i} 帧 VIX 与独立 RGB 参考不同",
            )
        check(
            int(copy[1]) == len(bgra) and copy[2].decode() == sha(bgra),
            f"第 {i} 帧回读与独立 BGRA 参考不同",
        )
        expected.append({"index": i, "rgb": sha(rgb), "bgra": sha(bgra), "drawable": int(copy[0])})
    check(
        len({r["rgb"] for r in expected}) == 4 and expected[1]["rgb"] == expected[2]["rgb"],
        "动态内容或复用结果不同",
    )
    return expected


def verify_inputs(text, host_lines, client):
    def records(tag):
        return [fields(row, tag) for row in text.splitlines() if row.startswith(tag + b" ")]

    inputs = records(b"MIX_INPUT")
    producers = {item["producer"] for item in inputs}
    check(
        len(inputs) == 2
        and len(producers) == 1
        and client not in producers
        and min(producers) > 0
        and [item["slot"] for item in inputs] == [0, 1]
        and all(item["valid"] for item in inputs),
        "XPC 生产者和渲染应用未独立运行",
    )
    surfaces = records(b"INPUT_SURFACE")
    ids = [v["surface"] for v in inputs]
    check(
        len(set(ids)) == 2
        and min(ids) > 0
        and [v["id"] for v in surfaces] == ids
        and all(
            v["width"] == W
            and v["height"] == H
            and v["format"] == 80
            and v["stride"] == 2112
            and v["planes"] == v["plane"] == 0
            and v["tex_usage"] == 1
            for v in surfaces
        ),
        "两张表面的属性不符",
    )
    check(sorted(r["surface"] for r in records(b"INPUT_RELEASE")) == sorted(ids), "输入表面未释放")
    native = [
        fields(row, b"SURFACE_INPUT") for row in host_lines if row.startswith(b"SURFACE_INPUT ")
    ]
    check(
        [v["surface"] for v in native] == ids
        and len({v["texture"] for v in native}) == 2
        and len({v["buffer"] for v in native}) == 2
        and all((v["width"], v["height"], v["pitch"]) == (W, H, PITCH) for v in native),
        "宿主原生表面纹理与生产者不同",
    )
    seeds = records(b"MIX_SEED")
    updates = records(b"INPUT_SYNC")
    check(len(seeds) == FRAMES and len(updates) == 2 * FRAMES, "缺少修改序号或上传记录")
    expected = [(True, True), (False, True), (False, False), (True, False), (False, True)]
    for i, seed in enumerate(seeds):
        for slot, key in enumerate(("background", "overlay")):
            v = updates[i * 2 + slot]
            check(
                i == seed["index"] == v["index"]
                and v["id"] == ids[slot]
                and v["texture"] == native[slot]["texture"]
                and v["seed"] == seed[key]
                and (i == 0 or (seed[key] != seeds[i - 1][key]) == expected[i][slot])
                and v["upload"] == SIZE * int(expected[i][slot]),
                "表面修改序号或传输字节不符",
            )
    return {
        "producer": min(producers),
        "inputs": native,
        "upload_bytes": [
            sum(v["upload"] for v in updates if v["index"] == i) for i in range(FRAMES)
        ],
    }


def queue_records(path, tag, key, slots):
    records = [
        fields(line, tag) for line in path.read_bytes().splitlines() if line.startswith(tag + b" ")
    ]
    check(
        len(records) == len(slots) and {r[key] for r in records} == slots,
        f"{tag} 队列数量或编号不符",
    )
    return {r[key]: r for r in records}


def verify_output(rows, text, app, inputs, multiple=False):
    target = [fields(row, b"SURFACE_TARGET") for row in rows if row.startswith(b"SURFACE_TARGET ")]
    check(
        len(target) == 2
        and [v["surface"] for v in target] == [v["surface"] for v in inputs]
        and len({v["texture"] for v in target}) == len({v["buffer"] for v in target}) == 2
        and all((v["width"], v["height"], v["pitch"]) == (W, H, PITCH) for v in target),
        "生产者与合成程序使用了不同的表面",
    )
    (gpu,) = [fields(row, b"RGFX07") for row in rows if row.startswith(b"RGFX07 ")]
    check(
        gpu["submits"] == gpu["draws"] == gpu["clears"] == 5
        and gpu["upload"] == 5 * 16
        and gpu["readback"] == 5 * SIZE
        and gpu["textures"] == 2
        and gpu["buffers"] == 3
        and gpu["pipelines"] == gpu["libraries"] == (2 if multiple else 1)
        and gpu["gpu_ns"] > 0,
        "生产者未独立提交 GPU 图层绘制",
    )
    progress = [
        fields(line, b"MIX_PRODUCER")
        for line in text.splitlines()
        if line.startswith(b"MIX_PRODUCER ")
    ]
    check(len(progress) == FRAMES, "缺少生产者回执")
    last = 0
    for index, row in enumerate(progress):
        check(
            row["index"] == index
            and row["entry"] == app["entry"]
            and (row["gpu_ns"] == last if index == 2 else row["gpu_ns"] > last),
            "生产者的系统设备或 GPU 工作时序不一致",
        )
        last = row["gpu_ns"]
    check(abs(last - gpu["gpu_ns"]) <= 5, "生产者回报的 GPU 用时与宿主不同")
    return {"targets": target, "host": gpu, "producer_samples": progress}


def verify_recovery(rows):
    refusals = []
    for tag in (b"LIBRARY_REFUSED", b"PIPELINE_REFUSED", b"RGFX07_PIPELINE"):
        (row,) = [fields(line, tag) for line in rows if line.startswith(tag + b" ")]
        refusals.append(row)
    lib, bad, good = refusals
    check(
        lib["object"] < bad["object"] < good["object"] and lib["seq"] < bad["seq"] < good["seq"],
        "未在两次拒绝后创建新管线",
    )
    return {"library": lib, "pipeline": bad, "accepted": good}


def verify_multiple(rows, log, app, producer):
    text = log.read_bytes()
    first = b"METAL_RESOURCE_FIRST kind=library entry=%d" % app["entry"]
    check(
        text.count(first) == 1
        and text.index(first) < text.index(b"METAL_PIPELINE ") < text.index(b"METAL_QUEUE_CLAIM ")
        and counters(log, "METAL_QUEUE_CLAIM")["entry"] == app["entry"]
        and counters(log, "MIX_RESOURCES_FIRST")["producer"] == producer,
        "资源和队列初始化顺序错误",
    )
    sources = [fields(r, b"PIPELINE_SOURCES") for r in rows if r.startswith(b"PIPELINE_SOURCES ")]
    made = [
        fields(r, b"RGFX07_PIPELINE")["object"] for r in rows if r.startswith(b"RGFX07_PIPELINE ")
    ]
    a, b = sources
    check(
        made == [a["object"], b["object"]]
        and a["format"] == b["format"] == 80
        and a["vertex"] == a["fragment"] == b["vertex"] < a["object"] < b["fragment"] < b["object"],
        "未通过两个独立库和两个管线绘制",
    )
    return sources


def verify(folder):
    run = json.loads((folder / "observed.json").read_bytes())
    host = folder / "host.txt"
    provider = folder / "provider.txt"
    log = folder / "client.txt"
    text = log.read_bytes()
    gpu_producer = run.get("gpu_producer", False)
    slots = {1, 2} if gpu_producer else {1}
    check(
        run["clean_checkout"]
        and run["rc"] == 0
        and run["boot"] == run["boot_after"]
        and run["ws"] == run["ws_after"]
        and not run["clients"]
        and not run["nodes"]
        and run["withdrawn"]
        and run["removed"]
        and run["launchd"]["removed"]
        and digest(host) == run["host_sha256"]
        and digest(provider) == run["provider_sha256"]
        and digest(log) == run["client_sha256"]
        and run["stop"]["sessions"] == len(slots),
        "构建、退出或日志不符",
    )
    app = counters(log, "MIX_CLIENT")
    done_by_slot = queue_records(provider, b"MUX_DONE", "slot", slots)
    peers = queue_records(provider, b"SYSTEM_QUEUE", "slot", slots)
    releases = queue_records(host, b"LIVE_RELEASE", "token", slots)
    done = done_by_slot[1]
    peer = peers[1]
    job = run["launchd"]
    check(
        peer["slot"] == done["slot"] == 1
        and peer["client"] == done["client"] == app["pid"]
        and peer["uid"] == job["owner"]
        and job["verified"]["parent"] == 1
        and app["entry"]
        == run["node"]["IORegistryEntryID"]
        == counters(log, "METAL_POOLED")["entry"]
        and counters(log, "MIX_FINISH") == {"success": 1}
        and counters(log, "METAL_EXIT_CLOSE")["commands"] == FRAMES
        and not any(x in text for x in (b"MIX_ERROR", b"METAL_MISSING", b"LAYER_PRESENT_FAILED")),
        "客户端身份、设备或完成记录不符",
    )
    rows = [
        x.split(b" ", 2)[2]
        for x in host.read_bytes().splitlines()
        if x.startswith(b"MUX_TRACE slot=1 ")
    ]
    result = verify_inputs(text, rows, app["pid"])
    if gpu_producer:
        output_rows = [
            x.split(b" ", 2)[2]
            for x in host.read_bytes().splitlines()
            if x.startswith(b"MUX_TRACE slot=2 ")
        ]
        check(
            peers[2]["client"] == done_by_slot[2]["client"] == result["producer"]
            and peers[2]["uid"] == job["owner"]
            and done_by_slot[2]["overlapping"] > 0
            and counters(provider, "MUX_CLOSED")["active"] == 2,
            "生产者没有独立占用第二条 GPU 队列",
        )
        result["writer"] = verify_output(
            output_rows, text, app, result["inputs"], run.get("multiple", False)
        )
        if run.get("multiple"):
            result["sources"] = verify_multiple(output_rows, log, app, result["producer"])
        if run.get("dual"):
            check(run.get("multiple"), "双队列验收需要两个绘制管线")
            result["app_queues"] = tahoe_device_queues.measure(rows, 3, 2, log)
            result["producer_queues"] = tahoe_device_queues.measure(output_rows, 2, 3)
        if run.get("retry"):
            result["recovery"] = verify_recovery(output_rows)
    if run.get("strip"):
        steps = [rows, output_rows] if gpu_producer else [rows]
        result["strips"] = []
        for stream in steps:
            items = [fields(r, b"METAL_STRIPS") for r in stream if r.startswith(b"METAL_STRIPS ")]
            check(
                items == [{"draws": FRAMES, "vertices": 4 * FRAMES, "first_sum": FRAMES}],
                "三角形条带的顶点范围不符",
            )
            result["strips"].extend(items)
    for slot in slots:
        check(
            releases[slot]["cancelled"] == 0
            and releases[slot]["frames"] == done_by_slot[slot]["frames"]
            and releases[slot]["down"] == done_by_slot[slot]["down"],
            "宿主与提供程序回收记录不一致",
        )
    result["pixels"] = inspect_pixels(folder, run["frames"], text)
    result["total_pixels"] = W * H * FRAMES
    (stats,) = [fields(row, b"RGFX07") for row in rows if row.startswith(b"RGFX07 ")]
    svc = counters(log, "METAL_SERVICE")
    check(
        stats["draws"] == stats["clears"] == stats["submits"] == svc["commands"] == FRAMES
        and stats["pipelines"] == stats["libraries"] == 1
        and stats["textures"] == stats["buffers"] == 4
        and stats["upload"] == svc["upload"] == sum(result["upload_bytes"]) == SIZE * 5
        and stats["readback"] == svc["readback"] == SIZE * FRAMES
        and stats["gpu_ns"] == svc["gpu_ns"] > 0
        and svc["created"] == svc["released"] == (27 if run.get("dual") else 18)
        and counters(log, "LAYER_READS")
        == {"blocks": 2 * FRAMES, "bytes": SIZE * FRAMES, "chunk": 524288},
        "GPU 提交、回读或资源回收不符",
    )
    result.update(app=app, host=stats, service=svc)
    if run.get("pci"):
        link = counters(log, "METAL_PCI")
        check(
            link["entry"] == app["entry"]
            and link["pci"] == counters(log, "METAL_POOLED")["parent"]
            and link["endpoint"] == run["backend"]["entry"] == run["node"]["JKMetalBackend"]
            and len(set(link.values())) == 3,
            "PCI、发布的加速器和实际图形服务端点不符",
        )
        result["pci"] = link
    if run.get("probe_display"):
        result["display_study"] = verify_study(run, folder, result)
    if run.get("boot_publication"):
        active = run["main_sample"]
        entry = app["entry"]
        route = run["route"]
        link = display_link(active, entry)
        selection = counters(log, "MIX_PRIMARY")
        check(
            selection == {"display": link["screen"], "entry": entry}
            and route["display"] == link["screen"]
            and route["framebuffer"] == link["framebuffer"]
            and route["current"]
            == route["screen"]["entry"]
            == route["iokit"]["entry"]
            == route["default"]["registry"]
            == entry
            and route["iokit"]["port"] == route["screen"]["port"] == route["default"]["port"] != 0
            and active["displays"][0]["gpu"].get("id") == active["default"]["id"] == entry
            and run["boot_study"]["entry"] == entry
            and run["boot_study"]["ws"]["pid"] == int(run["ws"])
            and run["applications"]["SurfaceMix"]["selection"]
            == ["_CGDirectDisplayCopyCurrentMetalDevice"]
            and run["applications"]["SurfaceProducer"]["selection"]
            == ["_MTLCreateSystemDefaultDevice"],
            "显示系统、独立应用、绘图队列与启动设备并非同一设备",
        )
        result["primary"] = selection
    return result


def playback(g, s, app, folder, info, capture, renew, monitor):
    log = app + ".log"
    with s.open(log, "wx"):
        pass
    src, out, err = g.ssh.exec_command(
        shlex.join(["/usr/bin/open", "-n", "-g", "-W", "--stderr", log, app]), timeout=48
    )
    src.close()
    record = folder / "client.txt"
    info["frames"] = []
    start = last = time.monotonic()
    try:
        while time.monotonic() - start < 40:
            if time.monotonic() - last > 3:
                renew()
                monitor()
                last = time.monotonic()
            with s.open(log, "rb") as f:
                data = f.read(65536)
            frames = re.findall(
                rb"^MIX_FRAME index=(\d+) x=(\d+) y=(\d+) width=(\d+) height=(\d+)\n",
                data,
                re.MULTILINE,
            )
            check(
                len(frames) <= FRAMES and len(frames) <= len(info["frames"]) + 1, "错过屏幕采样窗口"
            )
            if len(frames) > len(info["frames"]):
                i, x, y, w, h = map(int, frames[-1])
                check(i == len(info["frames"]) and (w, h) == (W, H), "应用画面编号或尺寸不符")
                with capture() as im:
                    check(x + w <= im.width and y + h <= im.height, "采样窗口越过屏幕边界")
                    region = im.crop((x, y, x + w, y + h))
                    region.save(folder / f"{i}.png")
                    info["frames"].append(
                        {
                            "index": i,
                            "position": [x, y, w, h],
                            "screen": im.size,
                            "sha256": sha(region.tobytes()),
                        }
                    )
                    print(f"VIX 已取样第 {i} 幅图层", flush=True)
            if out.channel.exit_status_ready():
                info["rc"] = out.channel.recv_exit_status()
                info["error"] = err.read(480).decode(errors="replace")
                if info["rc"] or b"MIX_ERROR" in data or b"METAL_EXIT_CLOSE" in data:
                    break
                if time.monotonic() - start > 14:
                    break
            time.sleep(0.04)
    finally:
        out.channel.close()
        s.get(log, str(record))
        info["client_sha256"] = digest(record)
    check(info.get("rc") == 0 and len(info["frames"]) == FRAMES, "合成应用未完成")


def run(
    g,
    s,
    cfg,
    folder,
    source,
    *,
    gpu_producer=True,
    probe_display=False,
    retry=False,
    multiple=False,
    dual=False,
    strip=False,
    pci=False,
    early=None,
):
    if early is not None:
        check(
            not probe_display and gpu_producer and source is not None,
            "开机主屏验收需要两个 GPU 进程和已构建的应用服务",
        )
        pci = True
        early_node = boot_display.published(g, s, early)
        boot_display.stage(g, s, early_node, early)
        mode = json.loads((early / "armed.json").read_bytes())["mode"]
    check(not dual or multiple, "双队列模式需要多管线生产者")
    check(
        gpu_producer or not (probe_display or retry or multiple), "这一模式需要两个独立 GPU 客户端"
    )
    _, bundle, _, target, _ = driver_config("catalog")
    driver = g.observe(s, "JKVgpuCatalog", bundle, target)
    node = g.registry("JKVgpuMetal")
    check(
        driver["loaded"] == driver["aux"] == target["uuid"]
        and driver["package"] == target
        and not owners(g.ssh)
        and (not exposed(g) if early is None else exposed(g) == [early_node]),
        "目录驱动或设备状态不符",
    )
    info = {
        "boot": g.boot(),
        "ws": g.read("/usr/bin/pgrep", "-x", "WindowServer"),
        "guest": guest_info(g.ssh),
        "console": console_ready(g.ssh),
        "vmx": cfg["vmx_pids"],
        "driver": driver,
        "gpu_producer": gpu_producer,
        "probe_display": probe_display,
        "retry": retry,
        "multiple": multiple,
        "dual": dual,
        "strip": strip,
        "pci": pci,
        "boot_publication": early.name if early else None,
        "backend": node,
        "host_binary_sha256": digest(HOST),
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT),
    }
    try:
        with staging(g.ssh, s) as root:
            prepare(g, s, root, source, info, service=True, folder=folder)
            app, info["applications"] = compile_app(
                g, s, root, folder, gpu_producer, retry, multiple, early is not None, dual, strip
            )
            study = DisplayStudy(g, s, root, folder, info) if probe_display else None
            close = None
            lease = publication(
                g, root, "serve-pci" if pci else "serve-display", info, observe=True
            )
            if early is not None:
                info["node"] = early_node
                tools = root + "/startup"
                s.mkdir(tools, 0o700)
                info["tools"] = build_probes(g, s, tools, folder)
                diagnose = route_diagnostic(g, s, tools, info)

                def keep():
                    boot_display.renew(g, s, early_node)

                def close():
                    boot_display.stop_publication(g, s, early)
                    info["withdrawn"] = not exposed(g)

                lease = nullcontext((early_node["IORegistryEntryID"], keep, None))
            with (
                screen(g.ssh.get_transport().get_username(), g.login) as capture,
                activation(g, s, root, cfg, node, info, 4) as control,
                installed(g, s, root, info, before_remove=close),
                backend(
                    g, cfg, root, node, folder, info, slots=4, foreground=True, control=control
                ) as monitor,
                lease as (entry, renew, read),
            ):
                verify_process(g, info)
                if early is not None:
                    if mode in boot_display.DEFERRED:
                        info["display_node"] = early_node
                        early_node = boot_display.activate(g, s, early_node, mode, early)
                        info["node"] = early_node
                    renew()
                    info["route"] = diagnose()
                    info["main_sample"] = aqua(g, s, tools, "active")
                    print("开机主屏路由", info["route"], flush=True)
                    write(folder / "online.json", info)
                if study:
                    study.before_render(capture, renew, read)
                playback(g, s, app, folder, info, capture, renew, monitor)
                if study:
                    study.after_render(entry, capture, renew, read)
            if study:
                study.finish()
    finally:
        for key in ("host", "provider"):
            original = folder / (key + ".log")
            if original.exists():
                (folder / (key + ".txt")).write_bytes(original.read_bytes())
        write(folder / "progress.json", info)
        if early is not None:
            info["boot_study"] = boot_display.collect(g, s, early)
        info.update(
            ws_after=g.read("/usr/bin/pgrep", "-x", "WindowServer"),
            boot_after=g.boot(),
            nodes=exposed(g),
            clients=owners(g.ssh),
        )
        write(folder / "observed.json", info)
    check(
        digest(HOST) == info["host_binary_sha256"] and preflight(require_media=False) == cfg,
        "宿主或测试机状态变化",
    )
    return verify(folder)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify", type=Path, help="只核验已归档的同一轮记录")
    parser.add_argument("--user")
    parser.add_argument("--host-key")
    parser.add_argument("--build", help="复用 artifacts 下已验证的系统服务构建")
    parser.add_argument("--pci", action="store_true", help="将发布节点挂接到 VMware 显示控制器")
    parser.add_argument("--primary", action="store_true", help="重启并自动接续开机主屏节点")
    parser.add_argument(
        "--triangle-strip", action="store_true", help="从第二个顶点开始以三角形条带绘制全屏四边形"
    )
    parser.add_argument(
        "--boot-publication",
        help="使用本次开机保留的 PCI 节点，从主屏 API 取设备，结束时撤销和清理",
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dual-queues", action="store_true", help="生产者和合成程序各用两条独立队列")
    mode.add_argument(
        "--multiple-pipelines",
        action="store_true",
        help="先建资源再请求队列，验证跨库管线及交替绘制",
    )
    mode.add_argument(
        "--retry-shaders", action="store_true", help="在生产者队列核验着色器库与管线失败后的恢复"
    )
    parser.add_argument(
        "--probe-display", action="store_true", help="在专用测试机切换和恢复主屏模式，核验访问记录"
    )
    mode.add_argument(
        "--cpu-producer", action="store_true", help="改用 CPU 生成两张图层，合成仍由 GPU 完成"
    )
    args = parser.parse_args()
    if args.cpu_producer and args.probe_display:
        parser.error("显示核验需要两个 GPU 客户端，无法同时选用 CPU 生产者")
    if args.verify:
        result = verify(args.verify)
    else:
        from tahoe_system_service import start_session

        check(args.user and args.host_key, "实机运行需要账号和已确认的主机公钥指纹")
        cfg = preflight(require_media=False)
        folder = CACHE / datetime.now().strftime("surface-mix-%Y%m%d-%H%M%S-%f")
        folder.mkdir()
        print(folder, flush=True)
        source = (CACHE / args.build).resolve() if args.build else None
        early = (CACHE / args.boot_publication).resolve() if args.boot_publication else None
        if early:
            nested = (
                early.name == "boot"
                and early.parent.name.startswith("surface-mix-")
                and early.parent.parent == CACHE.resolve()
            )
            check(
                (early.parent == CACHE.resolve() or nested)
                and early.is_dir()
                and (early / "armed.json").is_file()
                and not (early / "removed.json").exists(),
                "开机任务目录错误或已经回收",
            )
        if source is not None:
            check(source.parent == CACHE.resolve() and source.is_dir(), "构建目录错误")
        if args.primary:
            check(
                not early
                and not args.probe_display
                and not args.cpu_producer
                and source is not None
                and existing_build(source).get("pci"),
                "自动主屏模式需要已验证的 PCI 服务构建和 GPU 生产者",
            )
        login = getpass.getpass("Tahoe local account: ")
        with (
            exclusive(),
            start_session(
                cfg,
                args.user,
                args.host_key,
                login,
                folder,
                args.primary,
                pipe=args.primary,
                surfaces=args.primary,
                defer="rematch-metal" if args.primary else None,
            ) as (g, s, cfg, automatic),
        ):
            result = run(
                g,
                s,
                cfg,
                folder,
                source,
                gpu_producer=not args.cpu_producer,
                probe_display=args.probe_display,
                retry=args.retry_shaders,
                multiple=args.multiple_pipelines or args.dual_queues,
                dual=args.dual_queues,
                strip=args.triangle_strip,
                pci=args.pci,
                early=automatic or early,
            )
        write(folder / "verified.json", result)
    print(json.dumps(result, ensure_ascii=False, indent=2))
