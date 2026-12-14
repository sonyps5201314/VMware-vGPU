"""从 VIX 区域、原版示例日志和宿主 GPU 统计复核 01-primitive。"""

import argparse
import hashlib
import json
import re
import struct
from collections import Counter
from pathlib import Path

from PIL import Image
from prepare_tahoe import check, digest
from tahoe_metal import counters
from tahoe_multiplex import fields


def half(x):
    return struct.unpack("<e", struct.pack("<e", x))[0]


def srgb(x):
    x = half(x)
    return round(255 * (12.92 * x if x <= 0.0031308 else 1.055 * x ** (1 / 2.4) - 0.055))


def reference(image):
    # 原版顶点在 NDC 的 (±0.8,0.8) 和 (0,-0.8)。窗口四角由桌面裁圆。
    colors = [tuple(map(half, c)) for c in [(1, 0.3, 0.2), (0.8, 1, 0), (0.8, 0, 1)]]
    errors = Counter()
    background = Counter()
    pixels = image.load()
    for y in range(20, 492):
        for x in range(20, 492):
            b = (y + 0.5 - 51.2) / 409.6
            c = (x + 0.5 - 51.2) / 409.6 - b * 0.5
            a = 1 - b - c
            inside = min(a, b, c) >= 0
            expected = (
                tuple(srgb(a * u + b * v + c * w) for u, v, w in zip(*colors, strict=True))
                if inside
                else (255, 0, 0)
            )
            error = max(abs(p - r) for p, r in zip(pixels[x, y], expected, strict=True))
            (errors if inside else background)[error] += 1
    check(
        sum(errors.values()) == 84050 and max(errors) <= 1 and background == {0: 138734},
        "三角形插值或背景不符",
    )
    return {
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
    if "isolation" in run:
        import tahoe_isolation

        result = tahoe_isolation.verify(folder, run)
        check(result == run["isolation_results"], "故障会话证据与停服记录不一致")
        isolated = [result["line"]["end"]]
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


def verify(folder):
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
    vix = json.loads((folder / "vix.json").read_bytes())
    if "primitive" in run:
        check(
            run["primitive"]["pid"] == vix["window"]["pid"]
            and run["primitive"]["source_sha256"]
            == "2979e7750c60772f9ef82136243b7dc33e831ce010d7bcfba0a17f80f692a9e6",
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
    with Image.open(folder / "frame.png") as image:
        check(
            image.mode == "RGB"
            and image.size == (512, 512)
            and vix["window"]["title"] == "01 - Primitive"
            and hashlib.sha256(image.tobytes()).hexdigest() == vix["rgb"],
            "VIX 输出与窗口不符",
        )
        result = reference(image)
    client = folder / "client.txt"
    text = client.read_bytes()
    service = counters(client, "METAL_SERVICE")
    n = service["commands"]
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
    check(
        host["pipelines"] == host["libraries"] == 1
        and host["submits"] == host["clears"] == host["draws"] == n > 2
        and service["created"]
        == service["released"]
        == host["buffers"] + host["textures"] + host["fences"] + 2
        and service["upload"] == host["upload"] == 96
        and service["readback"] == host["readback"] == n * 1048576
        and service["gpu_ns"] == host["gpu_ns"] > 0
        and counters(client, "METAL_EXIT_CLOSE")["commands"] == n
        and counters(client, "METAL_IRQ")["received"] == service["interrupts"],
        "绘制、读写或资源释放不完整",
    )
    surfaces = [
        fields(x, b"LAYER_SURFACE") for x in text.splitlines() if x.startswith(b"LAYER_SURFACE ")
    ]
    copies = re.findall(
        rb"^LAYER_COPY surface=(\d+) bytes=1048576 sha256=([0-9a-f]{64})$", text, re.MULTILINE
    )
    check(
        len(surfaces) == host["textures"]
        and all(x["format"] == 81 and x["width"] == x["height"] == 512 for x in surfaces)
        and {int(x[0]) for x in copies} == {x["id"] for x in surfaces}
        and len(copies) == n
        and len({x[1] for x in copies}) == 1
        and counters(client, "LAYER_READS")
        == {"blocks": n * 2, "bytes": n * 1048576, "chunk": 524288}
        and [
            int(i)
            for i in re.findall(
                rb"^LAYER_TRANSFER index=(\d+) op=9 requests=1 bytes=1048576 elapsed_us=[1-9]\d*$",
                text,
                re.MULTILINE,
            )
        ]
        == list(range(n)),
        "静态图层的尺寸、回读或内容一致性检查失败",
    )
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
    print(json.dumps(verify(parser.parse_args().folder), indent=2))
