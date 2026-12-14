"""从 VIX 区域、原版示例日志和宿主 GPU 统计复核原版 Metal 示例。"""

import argparse
import hashlib
import json
import math
import re
from collections import Counter
from pathlib import Path

from metal_reference import depth_reference, f32, half, srgb
from PIL import Image
from prepare_tahoe import check, digest
from tahoe_metal import counters
from tahoe_multiplex import fields


def weights(theta, x, y):
    s, c = theta
    u, v = (x + 0.5) / 256 - 1, 1 - (y + 0.5) / 256
    b = (0.8 - (c * u - s * v)) / 1.6
    z = (s * u + c * v + 0.8) / 1.6 - b * 0.5
    return 1 - b - z, b, z


def rotation(pixels, count):
    angle = 0
    fits = []
    # 以稀疏覆盖掩码识别采样时的角度，随后独立验证完整区域的所有通道。
    for index in range(1, count + 1):
        angle = f32(angle + f32(0.01))
        theta = math.sin(angle), math.cos(angle)
        missed = sum(
            (min(weights(theta, x, y)) < 0) != (pixels[x, y] == (255, 0, 0))
            for x in range(20, 492, 8)
            for y in range(20, 492, 8)
        )
        fits.append((missed, index, theta))
    fits.sort()
    check(len(fits) > 1 and fits[0][0] < fits[1][0], "采样角度无法唯一确定")
    return fits[0][1:]


def coverage(theta):
    s, c = theta
    vertices = []
    for px, py in [(-0.8, 0.8), (0, -0.8), (0.8, 0.8)]:
        x, y = f32(px), f32(py)
        u = f32(f32(s * x) + f32(c * y))
        v = f32(f32(c * x) - f32(s * y))
        vertices.append((round((1 + u) * 65536), round((1 - v) * 65536)))

    return edges_covered(vertices)


def edges_covered(vertices):
    def orient(a, b, p):
        return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])

    if orient(*vertices[:3]) < 0:
        vertices.reverse()
    edges = list(zip(vertices, vertices[1:] + vertices[:1], strict=True))

    def inside(x, y):
        point = (x * 256 + 128, y * 256 + 128)
        for a, b in edges:
            side = orient(a, b, point)
            if side < 0 or (side == 0 and (b[1] > a[1] or (b[1] == a[1] and b[0] < a[0]))):
                return False
        return True

    return inside


def instances(step):
    sine = f32(0.1 * f32(math.sin(step)))
    cosine = f32(0.1 * f32(math.cos(step)))
    for i in range(32):
        r = i / 32
        x = r * 2 - 1 + 1 / 32
        y = f32(math.sin(f32(r + step) * math.tau))
        color = tuple(srgb(half(q)) for q in (r, 1 - r, max(0, math.sin(f32(math.tau * r)))))
        verts = []
        for u, v in ((-0.5, -0.5), (0.5, -0.5), (0.5, 0.5), (-0.5, 0.5)):
            a = f32(f32(sine * u + cosine * v) + x)
            b = f32(f32(cosine * u - sine * v) + y)
            verts.append((round((1 + a) * 65536), round((1 - b) * 65536)))
        yield (round((1 + x) * 256), round((1 - y) * 256)), color, verts


def instance_sample(image, count):
    pixels = image.load()
    theta = 0
    scores = []
    for n in range(1, count + 1):
        theta = f32(theta + f32(0.01))
        score = 0
        for (x, y), color, _ in instances(theta):
            if (
                20 <= x < 492
                and 20 <= y < 492
                and max(abs(a - b) for a, b in zip(pixels[x, y], color, strict=True)) <= 1
            ):
                score += 1
        scores.append((score, n, theta))

    # 颜色和矩阵均由原版程序给出。同一位置被多个实例覆盖时，保留最后一次绘制。
    def compare(index, angle):
        expected = {}
        for _, color, verts in instances(angle):
            test = edges_covered(verts)
            xx, yy = zip(*verts, strict=True)
            for y in range(max(20, min(yy) // 256), min(492, max(yy) // 256 + 1)):
                for x in range(max(20, min(xx) // 256), min(492, max(xx) // 256 + 1)):
                    if test(x, y):
                        expected[(x, y)] = color
        colors = Counter()
        background = Counter()
        for y in range(20, 492):
            for x in range(20, 492):
                q = expected.get((x, y))
                delta = max(abs(a - b) for a, b in zip(pixels[x, y], q or (255, 0, 0), strict=True))
                (colors if q else background)[delta] += 1
        return {
            "rotation_step": index,
            "region": [20, 20, 472, 472],
            "instance_max_channel_error": dict(colors),
            "background_max_channel_error": dict(background),
            "center": pixels[256, 256],
        }

    scores.sort(reverse=True)

    matches = []
    for _score, index, angle in scores[:5]:
        result = compare(index, angle)

        if (
            result["instance_max_channel_error"]
            and max(result["instance_max_channel_error"]) <= 1
            and max(result["background_max_channel_error"]) == 0
        ):
            matches.append(result)
    check(len(matches) == 1, "实例化图像未唯一匹配原版矩阵及颜色")
    return matches[0]


def reference(image, count=None):
    # 原版顶点在 NDC 的 (±0.8,0.8) 和 (0,-0.8)。窗口四角由桌面裁圆。
    colors = [tuple(map(half, c)) for c in [(1, 0.3, 0.2), (0.8, 1, 0), (0.8, 0, 1)]]
    errors = Counter()
    background = Counter()
    pixels = image.load()
    if count is not None:
        index, theta = rotation(pixels, count)
        covered = coverage(theta)
    for y in range(20, 492):
        for x in range(20, 492):
            if count is None:
                b = (y + 0.5 - 51.2) / 409.6
                c = (x + 0.5 - 51.2) / 409.6 - b * 0.5
                a = 1 - b - c
                inside = min(a, b, c) >= 0
            else:
                a, b, c = weights(theta, x, y)
                inside = covered(x, y)
            expected = (
                tuple(srgb(a * u + b * v + c * w) for u, v, w in zip(*colors, strict=True))
                if inside
                else (255, 0, 0)
            )
            error = max(abs(p - r) for p, r in zip(pixels[x, y], expected, strict=True))
            (errors if inside else background)[error] += 1
    check(
        errors and max(errors) <= 1 and background and max(background) == 0, "三角形插值或背景不符"
    )
    if count is None:
        check(sum(errors.values()) == 84050 and background == {0: 138734}, "静态图元覆盖不符")
    return ({"rotation_step": index} if count is not None else {}) | {
        "region": [20, 20, 472, 472],
        "triangle_max_channel_error": dict(errors),
        "background_max_channel_error": dict(background),
        "center": pixels[256, 256],
    }


def queue_records(folder, run, pid):
    provider = (folder / "provider.txt").read_bytes().splitlines()
    host = (folder / "host.txt").read_bytes().splitlines()
    done = [fields(row, b"MUX_DONE") for row in provider if row.startswith(b"MUX_DONE ")]
    released = [fields(row, b"LIVE_RELEASE") for row in host if row.startswith(b"LIVE_RELEASE ")]
    isolated = []
    if "retired_clients" in run:
        import tahoe_prelogin

        retired = tahoe_prelogin.retired_clients(folder, run)
        check(retired == run["retired_clients"], "登录期队列的回收记录有变化")
        for row in retired:
            check(row["end"]["client"] != pid, "原版应用自身未能正常完成")
            isolated.append(row["end"])
            released.remove(row["host"])
    if "isolation" in run:
        import tahoe_isolation

        result = tahoe_isolation.verify(folder, run)
        check(result == run["isolation_results"], "故障会话证据与停服记录不一致")
        isolated.append(result["line"]["end"])
        if "local" in result:
            local = result["local"]["end"]
            isolated.append(local)
            released.remove(result["local"]["host"])
        check(pid not in [row["client"] for row in isolated], "采样进程自身发生故障")
        order = [
            fields(line, b"SYSTEM_QUEUE")["client"]
            for line in provider
            if line.startswith(b"SYSTEM_QUEUE ")
        ]
        check(
            order.index(pid) > order.index(result["reuse"]["start"]["client"]),
            "原版应用早于故障恢复",
        )
    slots = {r["slot"] for r in done}
    check(
        len(slots) == len(done) == len(released) == run["stop"]["sessions"] - len(isolated)
        and {r["token"] for r in released} == slots
        and all(not r["cancelled"] for r in released),
        "未完整回收各队列",
    )
    if run.get("transport") == "launchd":
        job = run["launchd"]
        clients = [
            fields(row, b"SYSTEM_QUEUE") for row in provider if row.startswith(b"SYSTEM_QUEUE ")
        ]
        check(
            job["removed"]
            and job["verified"]["parent"] == 1
            and job["verified"]["uid"] == job["owner"] > 0
            and job["verified"]["pid"] == run["ready"]["pid"]
            and len(clients) == len(done) + len(isolated)
            and {(c["slot"], c["client"]) for c in clients}
            == {(c["slot"], c["client"]) for c in done + isolated}
            and all(c["uid"] in (job["owner"], job["display_uid"]) for c in clients),
            "系统服务或客户端身份不符",
        )
    else:
        check(slots == {1}, "单进程验收中出现额外队列")
    (record,) = [r for r in done if r["client"] == pid]
    (release,) = [r for r in released if r["token"] == record["slot"]]
    check(
        record["frames"] == release["frames"] and record["down"] == release["down"],
        "宿主与客体传输计数不同",
    )
    return record


def depth_frame(image, copies):
    width = image.width
    # 标题栏下的边线和圆角由 AppKit 绘制，仅在计算回读摘要时使用预期清屏颜色。
    raw = image.convert("RGBA").tobytes("raw", "BGRA")
    bg = bytes((89, 89, 89, 255))
    sha = hashlib.sha256()
    for y in range(width):
        b = 20 if y < 20 or y >= width - 20 else 1
        if y in (0, width - 1):
            sha.update(bg * width)
        else:
            sha.update(bg * b + raw[(width * y + b) * 4 : (width * y + width - b) * 4] + bg * b)
    key = sha.hexdigest()
    steps = [i for i, (_, v) in enumerate(copies, 1) if v.decode() == key]
    check(len(steps) == 1, "VIX 画面无法唯一对应回读帧，请检查遮挡或停帧")
    return {"rotation_step": steps[0], "matched_bgra": key}


def layer_lifetime(text, service, host):
    # MTKView 可先创建新图层再归还旧图层。宿主计数是累计创建数，池大小限制的是同时占用数。
    live = {}
    closed = []
    peak = 0
    retained = None
    for line in text.splitlines():
        if line.startswith(b"LAYER_SURFACE "):
            surface = fields(line, b"LAYER_SURFACE")["id"]
            check(surface > 0 and surface not in live and retained is None, "图层创建顺序异常")
            live[surface] = 0
            peak = max(peak, len(live))
            check(peak <= 4, "同时占用的图层超过真实回读槽数")
        elif line.startswith(b"LAYER_COPY "):
            surface = fields(line, b"LAYER_COPY")["surface"]
            check(surface in live and retained is None, "回读了未创建或已经释放的图层")
            live[surface] += 1
        elif line.startswith(b"LAYER_RELEASE "):
            surface = fields(line, b"LAYER_RELEASE")["surface"]
            check(live.get(surface, 0) > 0 and retained is None, "释放了未使用或已经归还的图层")
            closed.append({"id": surface, "copies": live.pop(surface)})
        elif line.startswith(b"METAL_EXIT_RETAINED "):
            check(retained is None, "退出时资源统计重复")
            retained = fields(line, b"METAL_EXIT_RETAINED")
    check(
        2 <= len(live) <= 3
        and all(live.values())
        and host["textures"] == len(live) + len(closed) + 1
        and host["buffers"] == len(live) + len(closed) + 8
        and service["created"] == service["released"]
        and retained == {"queue": 1, "objects": service["created"] - 2 * len(closed)}
        and sum(live.values()) + sum(x["copies"] for x in closed) == service["commands"],
        "图层、深度纹理和退出释放数量不一致",
    )
    return {
        "peak": peak,
        "closed": closed,
        "live_at_exit": len(live),
        "released_at_exit": retained["objects"],
    }


def depth_stats(rows, host, n, width, lighting):
    def records(tag):
        return [fields(row, tag) for row in rows if row.startswith(tag + b" ")]

    (depth,) = records(b"METAL_DEPTH")
    (geometry,) = records(b"METAL_GEOMETRY")
    check(
        depth
        == {
            "textures": 1,
            "states": 1,
            "passes": n,
            "clears": n,
            "stores": 0,
            "less": n,
            "writes": n,
            "back": n,
            "ccw": n,
        }
        and [x["format"] for x in records(b"DEPTH_PIPELINE")] == [250]
        and [(x["format"], x["width"], x["height"], x["usage"]) for x in records(b"DEPTH_TEXTURE")]
        == [(250, width, width, 4)]
        and [(x["compare"], x["write"]) for x in records(b"DEPTH_STATE")] == [(1, 1)]
        and geometry
        == {
            "indexed": n,
            "index_count": 36 * n,
            "index_bytes": 72 * n,
            "instanced": n,
            "instances": (1000 if lighting else 32) * n,
        }
        and host["buffers"] == host["textures"] + 7,
        "深度测试、背面剔除、索引或缓冲数量不符",
    )
    bulk = records(b"METAL_BULK")
    check(
        bulk == ([{"buffers": 3, "uploads": 6 * n, "bytes": 384000 * n}] if lighting else [])
        and [(r["slot"], r["bytes"], r["options"]) for r in records(b"METAL_BULK_BUFFER")]
        == ([(i, 384000, 16) for i in range(3)] if lighting else []),
        "实例缓冲的大块上传计数不符",
    )
    return {"depth": depth, "geometry": geometry, "bulk": bulk}


def verify(folder, sample="01-primitive"):
    targets = {
        "01-primitive": (
            "01 - Primitive",
            "2979e7750c60772f9ef82136243b7dc33e831ce010d7bcfba0a17f80f692a9e6",
        ),
        "02-argbuffers": (
            "02 - Argument Buffers",
            "399aa805c8c9f0892fdad6cb6b793a09001c522b09e27b1b4a7157f7bfdbd4a0",
        ),
        "03-animation": (
            "03 - Animation",
            "160eb39de323b3d0949a1fd10427b9e7d963c642cd8863f8b162f27624ffffd7",
        ),
        "04-instancing": (
            "04 - Instancing",
            "3691afb5a80d313aa11a4bd953c0f9683df9f45f58c3bfe56171804c4f3ed23f",
        ),
        "05-perspective": (
            "05 - Perspective",
            "7a88a16b04fb554ef644c8a65222e46bb9482af1e55f7843cd62fc7a30d2565b",
        ),
        "06-lighting": (
            "06 - Lighting",
            "ed1ba462f9c57f52c85fe4afd7839f412170eccce6794b1818c5a5db58d14ff8",
        ),
    }
    title, source = targets[sample]
    extra = sample != "01-primitive"
    instances_used = sample == "04-instancing"
    lighting = sample == "06-lighting"
    depth = sample == "05-perspective" or lighting
    rotating = sample == "03-animation" or instances_used or depth
    width = 1024 if lighting else 512
    size = width * width * 4
    directory = folder / sample if extra else folder
    stopped = folder / "stopped.json"
    if stopped.is_file():
        run = json.loads(stopped.read_bytes())
        route = json.loads((folder / "route.json").read_bytes())["route"]
        check(
            run["boot"] == run["boot_after"]
            and run["closed"]["guards"] == run["closed"]["released"] == 1
            and route["default"]["registry"]
            == route["iokit"]["entry"]
            == run["route"]["accelerator"]
            and route["default"]["port"] == route["iokit"]["port"] != 0,
            "主屏 IOKit 路由、默认设备或服务释放不符",
        )
    else:
        run = json.loads((folder / "report.json").read_bytes())
        check(run["exited"] and run["open_status"] == 0, "应用未正常退出")
    vix = json.loads((directory / "vix.json").read_bytes())
    if extra or "primitive" in run:
        built = run["argument_samples"][sample] if extra else run["primitive"]
        check(
            built["pid"] == vix["window"]["pid"]
            and built["source_sha256"] == source
            and built["repo"] == "a445632927e036b9e10ffa577c6876028092d9af",
            "Apple 示例源码或运行进程不符",
        )
    entry = run["node"]["IORegistryEntryID"]
    check(
        run["clean_checkout"]
        and run["window_server"] == run["ws_after"]
        and run["removed"]
        and run["withdrawn"]
        and not run["nodes"]
        and not run["clients"],
        "会话或清理不符",
    )
    for name in ("host", "provider"):
        check(digest(folder / (name + ".txt")) == run[name + "_sha256"], "日志摘要不符")
    client = directory / "client.txt"
    text = client.read_bytes()
    service = counters(client, "METAL_SERVICE")
    n = service["commands"]
    copies = re.findall(
        rb"^LAYER_COPY surface=(\d+) bytes=%d sha256=([0-9a-f]{64})$" % size, text, re.MULTILINE
    )
    images = []
    for i in range(3 if rotating else 1):
        suffix = f"-{i}" if i else ""
        record = json.loads((directory / f"vix{suffix}.json").read_bytes())
        with Image.open(directory / f"frame{suffix}.png") as image:
            check(
                image.mode == "RGB"
                and image.size == (width, width)
                and record["window"] == vix["window"]
                and vix["window"]["title"] == title
                and hashlib.sha256(image.tobytes()).hexdigest() == record["rgb"],
                "VIX 输出与窗口不符",
            )
            if depth:
                pixels = depth_frame(image, copies)
                pixels.update(depth_reference(image, pixels["rotation_step"], lighting))
            elif instances_used:
                pixels = instance_sample(image, n)
            else:
                pixels = reference(image, n if rotating else None)
            if "copies_before" in record:
                check(
                    0 < record["copies_before"] <= record["copies_after"] <= n
                    and pixels["rotation_step"] <= record["copies_after"]
                    and record["vix_ns"] > 0,
                    "VIX 采样、回读序号和时长不一致",
                )
                pixels["capture"] = {
                    key: record[key] for key in ("copies_before", "copies_after", "vix_ns")
                }
            images.append(pixels | {"rgb_sha256": record["rgb"]})
    result = images[0].copy()
    if rotating:
        steps = [r["rotation_step"] for r in images]
        check(steps == sorted(set(steps)), "动画采样停滞或帧顺序不符")
        result["samples"] = images
    done = queue_records(folder, run, vix["window"]["pid"])
    check(
        done["client"] == vix["window"]["pid"]
        and counters(client, "METAL_IOGPU") == {"entry": entry, "initialized": 1}
        and counters(client, "METAL_POOLED")["entry"] == entry,
        "应用进程或加速器不匹配",
    )
    prefix = f"MUX_TRACE slot={done['slot']} ".encode()
    (host,) = [
        fields(row[len(prefix) :], b"RGFX07")
        for row in (folder / "host.txt").read_bytes().splitlines()
        if row.startswith(prefix + b"RGFX07 ")
    ]
    upload = {
        "01-primitive": 96,
        "02-argbuffers": 112,
        "03-animation": 112 + 4 * n,
        "04-instancing": 76 + 7680 * n,
        "05-perspective": 200 + 7808 * n,
        "06-lighting": 840 + 384176 * n,
    }[sample]
    check(
        host["pipelines"] == host["libraries"] == 1
        and host["submits"] == host["clears"] == host["draws"] == n > 2
        and service["created"]
        == service["released"]
        == host["buffers"] + host["textures"] + host["fences"] + 2 + int(depth)
        and service["upload"] == host["upload"] == upload
        and service["readback"] == host["readback"] == n * size
        and service["gpu_ns"] == host["gpu_ns"] > 0
        and counters(client, "METAL_EXIT_CLOSE")["commands"] == n
        and counters(client, "METAL_IRQ")["received"] == service["interrupts"],
        "绘制、读写或资源释放不完整",
    )
    surfaces = [
        fields(x, b"LAYER_SURFACE") for x in text.splitlines() if x.startswith(b"LAYER_SURFACE ")
    ]
    check(
        len(surfaces) + int(depth) == host["textures"]
        and all(x["format"] == 81 and x["width"] == x["height"] == width for x in surfaces)
        and {int(x[0]) for x in copies} == {x["id"] for x in surfaces}
        and len(copies) == n
        and len({x[1] for x in copies}) == (n if rotating else 1)
        and counters(client, "LAYER_READS")
        == {"blocks": n * (size // 524288), "bytes": n * size, "chunk": 524288}
        and [
            int(i)
            for i in re.findall(
                rb"^LAYER_TRANSFER index=(\d+) op=9 requests=1 bytes=%d elapsed_us=[1-9]\d*$"
                % size,
                text,
                re.MULTILINE,
            )
        ]
        == list(range(n)),
        "图层尺寸、回读或内容一致性检查失败",
    )
    if depth:
        rows = [
            row[len(prefix) :]
            for row in (folder / "host.txt").read_bytes().splitlines()
            if row.startswith(prefix)
        ]
        result.update(depth_stats(rows, host, n, width, lighting))
        lifetime = layer_lifetime(text, service, host)
        if lifetime["closed"]:
            result["layer_lifetime"] = lifetime
    elif instances_used:
        (geometry,) = [
            fields(r[len(prefix) :], b"METAL_GEOMETRY")
            for r in (folder / "host.txt").read_bytes().splitlines()
            if r.startswith(prefix + b"METAL_GEOMETRY ")
        ]
        check(
            geometry
            == {
                "indexed": n,
                "index_count": 6 * n,
                "index_bytes": 12 * n,
                "instanced": n,
                "instances": 32 * n,
            }
            and host["buffers"] == host["textures"] + 5
            and 2 <= host["textures"] <= 3,
            "实例数、索引范围或资源占用不符",
        )
        result["geometry"] = geometry
    elif extra:
        rows = [
            r[len(prefix) :]
            for r in (folder / "host.txt").read_bytes().splitlines()
            if r.startswith(prefix)
        ]

        def one(tag):
            (item,) = [fields(r, tag) for r in rows if r.startswith(tag + b" ")]
            return item

        layout = one(b"ARGUMENT_LAYOUT")
        usage = one(b"METAL_ARGUMENTS")
        check(
            layout
            == {
                "library": one(b"PIPELINE_SOURCES")["vertex"],
                "slot": 0,
                "size": 16,
                "alignment": 8,
                "words": 2,
            }
            and usage == {"queries": 1, "draws": n, "references": n * 2}
            and counters(client, "METAL_ARGUMENT_LAYOUT")["status"] == 0
            and host["buffers"] == host["textures"] + (6 if rotating else 3)
            and 2 <= host["textures"] <= 3
            and b"FAILED" not in text
            and b"METAL_ABORT" not in text,
            "参数布局、绑定数量或托管资源不符",
        )
        result.update(layout=layout, arguments=usage)
    result.update(
        host=host,
        client_sha256=digest(client),
        bgra_sha256=copies[0][1].decode(),
        rgb_sha256=vix["rgb"],
    )
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument(
        "--sample",
        default="01-primitive",
        choices=[
            "01-primitive",
            "02-argbuffers",
            "03-animation",
            "04-instancing",
            "05-perspective",
            "06-lighting",
        ],
    )
    opts = parser.parse_args()
    print(json.dumps(verify(opts.folder, opts.sample), indent=2))
