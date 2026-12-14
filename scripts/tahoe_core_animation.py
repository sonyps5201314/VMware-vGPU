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
BYTES = 1920 * 1080 * 4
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


def exercise(g, s, base, folder, primary, renew, monitor):
    path = base + "/core-animation"
    out = folder / "animation"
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
        "frames": [],
    }
    log = out / "client.txt"
    with screen(g.ssh.get_transport().get_username(), g.login) as capture:
        renew()
        src, stdout, stderr = g.ssh.exec_command(
            shlex.join([path] + (["--primary"] if primary else [])), timeout=60
        )
        rows = []
        try:
            for line in stdout:
                rows.append(line)
                if line.startswith("CA_FRAME "):
                    info = fields(line.encode(), b"CA_FRAME")
                    i = len(report["frames"])
                    x, y = info["x"], info["y"]
                    check(
                        i < 5 and info["index"] == i and (info["width"], info["height"]) == SIZE,
                        "图层序号或大小不同",
                    )
                    with capture() as im:
                        check(
                            x + SIZE[0] <= im.width and y + SIZE[1] <= im.height,
                            "合成窗口越过屏幕",
                        )
                        part = im.crop((x, y, x + SIZE[0], y + SIZE[1]))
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


def reference(index):
    img = Image.new("RGB", (1920, 1080), (18, 34, 58))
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


def pixels(folder, report, client):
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
        and all((r["width"], r["height"], r["format"]) == (*SIZE, 80) for r in surfaces)
        and sorted(r["surface"] for r in records(client, b"LAYER_RELEASE")) == sorted(ids),
        "双缓冲回读、应用输出或图层生命周期不同",
    )
    result = []
    for i, (row, capture, copy) in enumerate(zip(regions, report["frames"], copies, strict=True)):
        surface, n, sha = copy
        rgb = reference(i)
        bgra = hashlib.sha256(rgb.convert("RGBA").tobytes("raw", "BGRA")).hexdigest()
        with Image.open(folder / f"{i}.png") as im:
            check(
                im.size == SIZE
                and im.mode == "RGB"
                and im.tobytes() == rgb.tobytes()
                and capture["rgb"] == hashlib.sha256(im.tobytes()).hexdigest(),
                f"VIX 第 {i} 幅图像不符",
            )
        w, h = capture["screen"]
        check(
            int(surface) in ids
            and int(n) == BYTES
            and sha.decode() == bgra
            and row["index"] == i
            and (row["width"], row["height"]) == SIZE
            and row["x"] + SIZE[0] <= w
            and row["y"] + SIZE[1] <= h
            and all(capture[k] == v for k, v in row.items()),
            f"GPU 第 {i} 幅回读或窗口定位不符",
        )
        result.append({"index": i, "rgb": capture["rgb"], "bgra": bgra, "surface": int(surface)})
    check(
        len({r["rgb"] for r in result}) == 5 and {r["surface"] for r in result} == set(ids),
        "缺少内容变化或图层复用",
    )
    return result


def verify(folder, run):
    import json

    from verify_metalcpp_triangle import queue_records

    out = folder / "animation"
    log = out / "client.txt"
    report = run["animation_client"]
    identity("\n".join(report["imports"]))
    client = log.read_bytes().splitlines()
    ca = counters(log, "CA_DEVICE")
    pid = ca["pid"]
    entry = run["node"]["IORegistryEntryID"]
    check(
        report == json.loads((out / "capture.json").read_bytes())
        and digest(log) == report["log"]
        and report["source"] == digest(SOURCE)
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
        and all((r["op"], r["requests"], r["bytes"]) == (9, 1, BYTES) for r in reads)
        and stats["gpu_ns"] == service["gpu_ns"] > 0
        and stats["upload"] == service["upload"] >= 2 * IMAGE
        and stats["submits"] == service["commands"] == service["interrupts"] == 16
        and service["created"] == service["released"]
        and stats["readback"] == service["readback"] == 5 * BYTES
        and counters(log, "LAYER_READS") == {"blocks": 80, "bytes": 5 * BYTES, "chunk": 524288}
        and counters(log, "METAL_EXIT_CLOSE") == {"commands": 16},
        "输入表面同步、GPU 执行或回读清理不完整",
    )
    verified = pixels(out, report, client)
    check(
        len({p["target"] for p in passes[1:]}) == 2
        and len({(p["target"], r["surface"]) for p, r in zip(passes[1:], verified, strict=True)})
        == 2,
        "合成目标未对应两个显示表面",
    )
    return {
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
        "pixels": SIZE[0] * SIZE[1] * len(verified),
        "service": service,
    }
