"""用系统 CARenderer 在主屏或默认设备合成图层，将每帧的 GPU 回执和实际桌面对应。"""

import hashlib
import math
import re
import shlex

from PIL import Image, ImageDraw
from prepare_tahoe import ROOT, check, digest
from tahoe_driver import write
from tahoe_metal import counters
from tahoe_multiplex import fields
from vm_screen import screen

SIZE = (1920, 1080)
IMAGE = 1280 * 768 * 4
SOURCE = ROOT / "guest-metal/CoreAnimation.m"


def identity(imports):
    check(
        all(
            s in imports
            for s in (
                "_OBJC_CLASS_$_CARenderer",
                "_OBJC_CLASS_$_CALayer",
                "_OBJC_CLASS_$_CAMetalLayer",
                "_kCARendererMetalCommandQueue",
                "_CGDirectDisplayCopyCurrentMetalDevice",
                "_MTLCreateSystemDefaultDevice",
                "_IOSurfaceCreate",
            )
        )
        and not any(
            s in imports
            for s in (
                "JKIOGPU",
                "Rgfx",
                "_IORegistry",
                "_IOService",
                "_socket",
                "_dlopen",
                "_dlsym",
            )
        ),
        "合成客户端必须仅经系统框架提交",
    )


def exercise(g, s, base, folder, primary, renew, monitor, *, full=False, repeat=False):
    path = base + ("/repeat-animation" if repeat else "/core-animation")
    out = folder / ("repeat" if repeat else "animation")
    out.mkdir()
    s.put(str(SOURCE), path + ".m")
    sha = g.read("/usr/bin/shasum", "-a", "256", path + ".m").split()[0]
    check(sha == digest(SOURCE), "合成程序源文件摘要错误")
    renew()
    args = [
        "/usr/bin/xcrun",
        "clang",
        "-arch",
        "x86_64",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fobjc-arc",
    ]
    for fw in (
        "Foundation",
        "AppKit",
        "Metal",
        "CoreGraphics",
        "QuartzCore",
        "IOSurface",
    ):
        args.extend(["-framework", fw])
    g.read(*args, path + ".m", "-o", path)
    imports = g.read("/usr/bin/xcrun", "nm", "-u", path)
    identity(imports)
    report = {
        "source": sha,
        "binary": g.read("/usr/bin/shasum", "-a", "256", path).split()[0],
        "imports": imports.splitlines(),
        "primary": primary,
        "full": full,
        "frames": [],
    }
    log = out / "client.txt"
    with screen(g.ssh.get_transport().get_username(), g.login) as capture:
        renew()
        mode = ["--display-output"] if full else ["--primary"] if primary else []
        src, stdout, stderr = g.ssh.exec_command(shlex.join([path, *mode]), timeout=60)
        rows = []
        try:
            for line in stdout:
                rows.append(line)
                if line.startswith("CA_FRAME "):
                    info = fields(line.encode(), b"CA_FRAME")
                    i = len(report["frames"])
                    x, y = info["x"], info["y"]
                    check(
                        i < 5 and info["index"] == i,
                        "图层序号或大小不同",
                    )
                    with capture() as im:
                        w, h = im.size if full else SIZE
                        check(
                            (info["width"], info["height"]) == (w, h)
                            and x + w <= im.width
                            and y + h <= im.height,
                            "合成窗口越过屏幕",
                        )
                        part = im.crop((x, y, x + w, y + h))
                        part.save(out / f"{i}.png")
                        report["frames"].append(
                            info
                            | {
                                "screen": list(im.size),
                                "rgb": hashlib.sha256(part.tobytes()).hexdigest(),
                            }
                        )
                    renew()
                    monitor()
                    src.write(b"G")
                    src.flush()
            report["rc"] = stdout.channel.recv_exit_status()
            log.write_bytes("".join(rows).encode() + stderr.read())
            report["log"] = digest(log)
        finally:
            src.close()
            stdout.channel.close()
            write(out / "capture.json", report)
    check(
        report["rc"] == 0 and len(report["frames"]) == 5,
        "Core Animation 未完成五帧显示",
    )
    return report


def reference(index, size=SIZE):
    img = Image.new("RGB", size, (18, 34, 58))
    src = Image.new("RGB", (1280, 768))
    draw = ImageDraw.Draw(src)
    sun = 834 if index < 3 else 476
    for y in range(768):
        line = 767 - y
        band = y // 24
        draw.line((0, line, 1279, line), (227 - 5 * band, 142 - 3 * band, 93 + 3 * band))
        r2 = 148**2 - (y - 480) ** 2 - 1
        if r2 >= 0:
            r = math.isqrt(r2)
            draw.line((sun - r, line, sun + r, line), "#ffdfa2")
    for x in range(1280):
        far = max(345 - abs(x - 584) // 3, 285 - abs(x - 1088) // 2)
        near = max(120 + x // 9, 264 - x // 4)
        draw.line((x, 768 - far, x, 767), "#675a88")
        draw.line((x, 768 - near, x, 767), "#233958")
    draw.rectangle((0, 672, 1279, 767), "#172e47")
    img.paste(src, (320, 156))

    def blend(rect, rgb):
        lut = [a // 2 + round(v * 127 / 255) for a in rgb for v in range(256)]
        img.paste(img.crop(rect).point(lut), rect)

    x, y = 80 + 248 * index, 96 + 40 * index
    blend((x, y, x + 768, y + 560), (244, 102, 70))
    blend((668, 316, 1484, 940), (42, 220, 194))
    return img


def records(lines, tag):
    return [fields(row, tag) for row in lines if row.startswith(tag + b" ")]


def geometry(report):
    if not report.get("full"):
        return SIZE
    check(report["primary"] and len(report["frames"]) == 5, "全屏输出需要五个主屏样本")
    w, h = report["frames"][0]["screen"]
    check(
        1920 <= w <= 4096
        and 1080 <= h <= 4096
        and ((w * 4 + 255) & ~255) * h <= 16 * 1024 * 1024
        and all(f["screen"] == [w, h] and not (f["x"] or f["y"]) for f in report["frames"]),
        "全屏尺寸或位置错误",
    )
    return w, h


def pixels(folder, report, client):
    size = geometry(report)
    copies = re.findall(
        rb"^LAYER_COPY surface=(\d+) bytes=(\d+) sha256=([a-f0-9]{64})$",
        b"\n".join(client),
        re.MULTILINE,
    )
    regions = records(client, b"CA_FRAME")
    surfaces = records(client, b"LAYER_SURFACE")
    ids = [r["id"] for r in surfaces]
    check(
        len(copies) == len(regions) == len(report["frames"]) == 5
        and len(ids) == len(set(ids)) == 2
        and all((r["width"], r["height"], r["format"]) == (*size, 80) for r in surfaces)
        and sorted(r["surface"] for r in records(client, b"LAYER_RELEASE")) == sorted(ids),
        "双缓冲回读、应用输出或图层生命周期不同",
    )
    result = []
    for i, (row, capture, copy) in enumerate(zip(regions, report["frames"], copies, strict=True)):
        surface, n, sha = copy
        rgb = reference(i, size)
        bgra = hashlib.sha256(rgb.convert("RGBA").tobytes("raw", "BGRA")).hexdigest()
        with Image.open(folder / f"{i}.png") as im:
            check(
                im.size == size
                and im.mode == "RGB"
                and im.tobytes() == rgb.tobytes()
                and capture["rgb"] == hashlib.sha256(im.tobytes()).hexdigest(),
                f"VIX 第 {i} 幅图像不符",
            )
        w, h = capture["screen"]
        check(
            int(surface) in ids
            and int(n) == size[0] * size[1] * 4
            and sha.decode() == bgra
            and row["index"] == i
            and (row["width"], row["height"]) == size
            and row["x"] + size[0] <= w
            and row["y"] + size[1] <= h
            and all(capture[k] == v for k, v in row.items()),
            f"GPU 第 {i} 幅回读或窗口定位不符",
        )
        result.append({"index": i, "rgb": capture["rgb"], "bgra": bgra, "surface": int(surface)})
    check(
        len({r["rgb"] for r in result}) == 5 and {r["surface"] for r in result} == set(ids),
        "缺少内容变化或图层复用",
    )
    return result


def verify_display_output(folder, run, host, passes, reads, size, client_pid):
    import json

    from tahoe_boot_display import verify as boot

    study = boot(folder / "boot")
    config = json.loads((folder / "boot/armed.json").read_bytes())
    ws = study["ws"]["pid"]
    entry = study["entry"]
    history = run["access"]["before_close"]
    provider = run["ready"]["pid"]
    check(
        config.get("display_output")
        and run["primary"]
        and run["main_device"] == entry
        and study == run["boot_study"]
        and ws == int(run["window_server"])
        and history["entry"] == entry
        and not history["dropped"]
        and not history["pending"],
        "主屏身份、提交或访问历史不完整",
    )
    commits = [r for r in history["rows"] if r["kind"] == 27]
    queries = [r for r in history["rows"] if r["kind"] == 28 and r["pid"] == provider]
    flushes = sum(
        r["count"]
        for r in study["window_server"]
        if r["kind"] == 7 and r["key"] == 10 and not r["result"]
    )
    frames = records(host, b"OUTPUT_FRAME")
    tables = records(host, b"OUTPUT_TABLE")
    shared = "--display-launchd" in run["launchd"]["spec"]["ProgramArguments"]
    if shared:
        front = (folder / "provider.txt").read_bytes().splitlines()
        back = (folder / "host.txt").read_bytes().splitlines()
        check(not tables, "共享屏幕不应重复创建客户端显示器")
        tables = records(back, b"OUTPUT_CONTROL")
        responses = records(front, b"OUTPUT_READY")
        (start,) = [
            i
            for i, line in enumerate(front)
            if line.startswith(b"SYSTEM_QUEUE ")
            and fields(line, b"SYSTEM_QUEUE")["client"] == client_pid
        ]
        check(
            tables
            and len(responses) == len(tables)
            and any(line.startswith(b"OUTPUT_READY ") for line in front[:start]),
            "合成客户端建立队列前没有独立的显示回执",
        )
        for state, ack in zip(tables, responses, strict=True):
            key = state["generation"], state["hash"]
            (commit,) = [c for c in commits if (c["key"], c["result"]) == key]
            (query,) = [q for q in queries if (q["key"], q["result"]) == key]
            check(
                commit["first"] < query["first"]
                and state["entry"] == entry
                and state["owner"] == ws
                and all(
                    ack[k] == state[k]
                    for k in (
                        "entry",
                        "owner",
                        "generation",
                        "transaction",
                        "hash",
                        "flushes",
                        "ack",
                    )
                )
                and state["parts"] == (state["entries"] + 255) // 256
                and state["ack"] > 0
                and state["storage_w"] == (state["screen_w"] + 63) // 64 * 64
                and state["storage_h"] == (state["screen_h"] + 1) // 2 * 2,
                "主屏状态和独立控制应答不一致",
            )
    check(
        len(frames) == 5
        and tables
        and flushes
        and commits
        and queries
        and all(c["pid"] == ws and c["count"] == 1 for c in commits)
        and sum(q["count"] for q in queries) >= len(frames)
        and b"OUTPUT_WITHDRAWN" not in (folder / "provider.txt").read_bytes(),
        "未取得显示进程的提交、刷新或五次宿主输出",
    )
    previous = None
    pending = iter(tables)
    current = None
    for row, render, read in zip(frames, passes[1:], reads, strict=True):
        key = (row["generation"], row["hash"])
        if current is None or current["generation"] != row["generation"]:
            if shared:
                (current,) = [
                    t
                    for t in tables
                    if (t["generation"], t["hash"]) == key
                    and (t["screen_w"], t["screen_h"]) == size
                    and t["ack"] == row["ack"]
                ]
            else:
                current = next(pending, None)
            check(
                current
                and current["entries"] in range(2, 1025)
                and current["parts"] == (current["entries"] + 255) // 256
                and current["ack"] > 0,
                "颜色表分块或原生呈现应答缺失",
            )
        (commit,) = [c for c in commits if (c["key"], c["result"]) == key]
        (query,) = [q for q in queries if (q["key"], q["result"]) == key]
        check(
            commit["first"] < query["first"]
            and row["entry"] == entry
            and row["owner"] == ws
            and all(
                row[k] == current[k]
                for k in ("entry", "owner", "transaction", "generation", "hash", "ack")
            )
            and (row["width"], row["height"]) == size == (row["screen_w"], row["screen_h"])
            and row["stride"] >= size[0] * 4
            and row["pitch"] == (size[0] * 4 + 255) & ~255
            and row["texture"] == render["target"]
            and row["seq"] == render["seq"] + 1 == read["index"] + 1
            and row["bytes"] == read["bytes"] == row["pitch"] * size[1]
            and 0 < row["flushes"] <= flushes
            and row["elapsed_us"] > 0
            and (
                previous is None
                or (
                    row["flushes"] >= previous["flushes"]
                    and row["generation"] >= previous["generation"]
                )
            ),
            "输出的颜色表、刷新代次、绘制目标、应答或尺寸不一致",
        )
        previous = row
    check(shared or next(pending, None) is None, "存在没有对应画面的宿主颜色事务")
    return {
        "window_server": ws,
        "provider": provider,
        "events": history["events"],
        "flushes": flushes,
        "commits": commits,
        "queries": queries,
        "tables": tables,
        "frames": frames,
        **({"shared": True} if shared else {}),
    }


def verify(folder, run, *, repeat=False):
    import json

    from verify_metalcpp_triangle import queue_records

    out = folder / ("repeat" if repeat else "animation")
    log = out / "client.txt"
    report = run["repeat_client" if repeat else "animation_client"]
    size = geometry(report)
    full = bool(run.get("display_output"))
    frame_bytes = ((size[0] * 4 + 255) & ~255) * size[1]
    source_file = (
        SOURCE
        if "full" in report
        else ROOT / "evidence/2026-12-14/ca-renderer/CoreAnimation-1080p.m"
    )
    identity("\n".join(report["imports"]))
    client = log.read_bytes().splitlines()
    ca = counters(log, "CA_DEVICE")
    pid = ca["pid"]
    entry = run["node"]["IORegistryEntryID"]
    check(
        report == json.loads((out / "capture.json").read_bytes())
        and digest(log) == report["log"]
        and report["source"] == digest(source_file)
        and full == bool(report.get("full"))
        and re.fullmatch("[0-9a-f]{64}", report["binary"])
        and report["rc"] == 0
        and client.count(b"CA_WARM") == 1
        and client.count(b"CA_FINISHED success=1") == 1
        and not any(
            t.startswith(
                (
                    b"METAL_ABORT ",
                    b"METAL_MISSING ",
                    b"CA_ERROR ",
                    b"LAYER_PRESENT_FAILED",
                )
            )
            for t in client
        )
        and pid != int(run["window_server"])
        and ca["primary"] == report["primary"] == run["primary"]
        and ca["entry"]
        == entry
        == run["active"]["default"]["id"]
        == counters(log, "METAL_POOLED")["entry"]
        and (not run["primary"] or entry == run["main_device"])
        and run["removed"]
        and run["withdrawn"]
        and run["ws_after"] == run["window_server"]
        and not run["clients"]
        and not run["nodes"]
        and run["closed"]["guards"] == run["closed"]["released"] == 1
        and digest(folder / "provider.txt") == run["provider_sha256"]
        and digest(folder / "host.txt") == run["host_sha256"],
        "合成进程、设备或服务回收不一致",
    )
    rec = queue_records(folder, run, pid)
    prefix = f"MUX_TRACE slot={rec['slot']} ".encode()
    host = [
        line[len(prefix) :]
        for line in (folder / "host.txt").read_bytes().splitlines()
        if line.startswith(prefix)
    ]
    (stats,) = records(host, b"RGFX07")
    (lib,) = records(host, b"METAL_LIBRARY_REGION")
    (sampler,) = records(host, b"METAL_SAMPLER")
    (geom,) = records(host, b"METAL_GEOMETRY")
    (composition,) = records(host, b"METAL_COMPOSITION")
    (source,) = records(host, b"SURFACE_INPUT")
    pipeline = records(host, b"METAL_PIPELINE_STATE")
    passes = records(host, b"METAL_LAYER_PASS")
    sync = records(client, b"INPUT_SYNC")
    reads = records(client, b"LAYER_TRANSFER")
    service = counters(log, "METAL_SERVICE")
    check(
        lib["bytes"] > 16384
        and lib["parts"] == (lib["bytes"] + 72 + 65535) // 65536
        and stats["libraries"] == 1
        and stats["pipelines"] == len(pipeline) == 4
        and all(p["vertex_constants"] and p["fragment_constants"] for p in pipeline)
        and sum(p["blend"] for p in pipeline) == 2
        and sum(p["attributes"] == 4 for p in pipeline) == 3
        and all(
            p["vertex"] == lib["object"] == p["fragment"]
            for p in records(host, b"PIPELINE_SOURCES")
        )
        and sampler["status"] == 0
        and stats["textures"] == 3
        and stats["clears"] == 5,
        "系统库、顶点布局、混合或采样器缺失",
    )
    check(
        [p["seq"] for p in passes] == [2, 3, 6, 9, 12, 15]
        and len({p["queue"] for p in passes}) == 1
        and all(p["indexed"] == 4 and p["blended"] == 3 and p["gpu_ns"] > 0 for p in passes[1:])
        and sum(p["gpu_ns"] for p in passes) <= stats["gpu_ns"]
        and geom["indexed"]
        == stats["draws"]
        == composition["indexed"]
        == sum(p["indexed"] for p in passes)
        and geom["index_count"] == 6 * stats["draws"]
        and geom["index_bytes"] == 12 * stats["draws"]
        and composition["blended"] == sum(p["blended"] for p in passes),
        "QuartzCore 每帧完成、索引绘制或透明混合计数错误",
    )
    check(
        [s["index"] + 1 for s in sync] == [p["seq"] for p in passes]
        and [s["upload"] for s in sync] == [IMAGE, 0, 0, 0, IMAGE, 0]
        and source["surface"]
        == counters(log, "CA_IMAGE")["id"]
        == counters(log, "INPUT_RELEASE")["surface"]
        and all(s["id"] == source["surface"] and s["texture"] == source["texture"] for s in sync)
        and len({s["seed"] for s in sync[:4]}) == len({s["seed"] for s in sync[4:]}) == 1
        and sync[0]["seed"] != sync[-1]["seed"]
        and [r["index"] for r in reads] == [3, 6, 9, 12, 15]
        and all(
            (r["op"], r["requests"], r["bytes"]) == (12 if full else 9, 1, frame_bytes)
            for r in reads
        )
        and stats["gpu_ns"] == service["gpu_ns"] > 0
        and stats["upload"] == service["upload"] >= 2 * IMAGE
        and stats["submits"] == service["commands"] == service["interrupts"] == 16
        and service["created"] == service["released"]
        and stats["readback"] == service["readback"] == 5 * frame_bytes
        and counters(log, "LAYER_READS")
        == {
            "blocks": 5 * ((frame_bytes + 524287) // 524288),
            "bytes": 5 * frame_bytes,
            "chunk": 524288,
        }
        and counters(log, "METAL_EXIT_CLOSE") == {"commands": 16},
        "输入表面同步、GPU 执行或回读清理不完整",
    )
    verified = pixels(out, report, client)
    display = (
        {"output": verify_display_output(folder, run, host, passes, reads, size, pid)}
        if full
        else {}
    )
    check(
        len({p["target"] for p in passes[1:]}) == 2
        and len({(p["target"], r["surface"]) for p, r in zip(passes[1:], verified, strict=True)})
        == 2,
        "合成目标未对应两个显示表面",
    )
    return {
        **display,
        "pid": pid,
        "window_server": int(run["window_server"]),
        "entry": entry,
        "primary": run["primary"],
        "host": stats,
        "library": lib,
        "queue": rec,
        "passes": passes,
        "composition": composition,
        "geometry": geom,
        "sampler": sampler,
        "source": source,
        "frames": verified,
        "pixels": size[0] * size[1] * len(verified),
        "service": service,
    }


def verify_reuse(first, second):
    check(
        first["pid"] != second["pid"]
        and first["queue"]["slot"] != second["queue"]["slot"]
        and first["entry"] == second["entry"]
        and first["window_server"] == second["window_server"]
        and first["output"]["shared"]
        and second["output"]["shared"]
        and first["output"]["provider"] == second["output"]["provider"]
        and first["output"]["tables"] == second["output"]["tables"],
        "两个进程没有复用同一发布或控制通道",
    )
    a = first["output"]["frames"]
    b = second["output"]["frames"]
    check(
        len({(r["entry"], r["transaction"], r["generation"], r["ack"], r["hash"]) for r in a + b})
        == 1
        and a[0]["flushes"] < a[-1]["flushes"] <= b[0]["flushes"] < b[-1]["flushes"]
        and [(v["rgb"], v["bgra"]) for v in first["frames"]]
        == [(v["rgb"], v["bgra"]) for v in second["frames"]],
        "主屏状态已更换、刷新未推进或画面不一致",
    )
