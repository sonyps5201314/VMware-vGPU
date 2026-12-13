"""用 Apple CAMetalLayer 的实际 drawable 显示 GPU 图像，独立核对屏幕、回读和回收。"""

import argparse
import getpass
import hashlib
import re
import shlex
import subprocess
import tarfile
import time
from datetime import datetime
from itertools import pairwise
from statistics import median

from client_test import HOST
from metal_readback import DRAW_START, FRAME, PROFILE_BYTES, paint
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import (
    MODES,
    aqua,
    backend,
    build_probes,
    display_link,
    exposed,
    publication,
)
from tahoe_driver import Guest, staging, write
from tahoe_metal import REV, WRAPPERS, build, cleanup, console_ready, counters
from tahoe_multiplex import fields, owners
from tahoe_probe import preflight
from tahoe_provider import app_run
from tahoe_ssh import guest_info, session
from vm_screen import WindowCheck, expected_rgb, screen
from vmnet_metal import package, provider_finished

FRAMES = 6
PAIRS = 14
WARMUP = 2
DEFAULT = (128, 128)
WIDE = [(959, 539), (1920, 1080)]
CHUNK = 512 * 1024


def layout(size):
    width, height = size
    check(
        size == DEFAULT or (128 < width <= 4096 and 128 < height <= 4096),
        "绘制尺寸无效",
    )
    pitch = (width * 4 + 255) // 256 * 256
    total = pitch * height
    check(total <= 16 * 1024 * 1024, "单个图层超过回读区")
    return {
        "pitch": pitch,
        "padded": total,
        "pixels": width * height,
        "blocks": (total + CHUNK - 1) // CHUNK,
        "last": (total - 1) % CHUNK + 1,
    }


def reference(seed, index, size, *, rgb):
    w, h = size
    layout(size)
    if size == DEFAULT:
        check(not rgb, "旧版图层的屏幕参考由 expected_rgb 生成")
        raw = bytearray(FRAME)
        paint(raw, seed, DRAW_START + index)
        return raw
    value = (seed + 37 * index) % 256
    rotated = (value * 8) % 256 + value // 32
    x = w // 4 + value * w // 512
    y = h // 4 + rotated * h // 512

    def pixel(red, green, blue):
        return bytes((red, green, blue)) if rgb else bytes((blue, green, red, 255))

    top = pixel(value, 47, 229) * x + pixel(196, value, 33) * (w - x)
    bottom = pixel(55, 199, value) * x + pixel(255 - value, 32, 111) * (w - x)
    return top * y + bottom * (h - y)


def playback(g, s, app, path, capture, seed, dimensions=DEFAULT):
    log = app + ".log"
    with s.open(log, "wx"):
        pass
    args = ["/usr/bin/open", "-n", "-g", "-W", "--stderr", log, app]
    src, out, _err = g.ssh.exec_command(shlex.join(args), timeout=95)
    src.close()
    trial = WindowCheck(capture, seed)
    frames = []
    failures = []
    pending = b""
    begin = time.monotonic()
    try:
        with (
            (path / "client.log").open("xb") as rec,
            s.open(log, "rb", bufsize=0) as stream,
        ):
            while True:
                check(time.monotonic() - begin < 85, "等待显示层完成超时")
                part = stream.read(16384)
                if part:
                    rec.write(part)
                    rec.flush()
                    *lines, pending = (pending + part).split(b"\n")
                    for line in lines:
                        if not line.startswith(b"LAYER_FRAME "):
                            continue
                        row = fields(line, b"LAYER_FRAME")
                        index, x, y, size = (row[k] for k in ("index", "x", "y", "size"))
                        height = row.get("height", size)
                        legacy = dimensions == DEFAULT
                        check(
                            0 <= index < FRAMES
                            and (
                                (legacy and size in (256, 512) and height == size)
                                or (not legacy and (size, height) == dimensions)
                            ),
                            "画面编号或大小不符",
                        )
                        try:
                            pixels = (
                                expected_rgb(seed, DRAW_START + index, size)
                                if legacy
                                else reference(seed, index, dimensions, rgb=True)
                            )
                            sample = trial.sample(index, x, y, size, height, pixels)
                            frames.append(sample)
                        except (ValueError, RuntimeError) as exc:
                            failures.append(str(exc))
                    continue
                if out.channel.exit_status_ready():
                    current = (path / "client.log").read_bytes()
                    if provider_finished(current) or any(
                        b in current
                        for b in (
                            b"LAYER_ERROR",
                            b"METAL_MISSING",
                            b"METAL_UNRELEASED",
                            b"LAYER_PRESENT_FAILED",
                        )
                    ):
                        break
                time.sleep(0.025)
        check(out.channel.recv_exit_status() == 0, "启动测试应用时出错")
    finally:
        out.channel.close()
    result = {
        "seconds": round(time.monotonic() - begin, 5),
        "frames": frames,
        "failures": failures,
    }
    write(path / "screen.json", result)
    return result


def transfers(text, metrics, count, compare):
    lines = [line for line in text.splitlines() if line.startswith(b"LAYER_TRANSFER")]
    if metrics["padded"] <= FRAME:
        check(not lines and b"LAYER_READS" not in text, "小图层不应占用大回读区")
        return []
    check(len(lines) == count, "图层回读次数不符")
    result = []
    for i, line in enumerate(lines):
        op = 4 if compare and i % 4 in (0, 3) else 9
        requests = metrics["blocks"] if op == 4 else 1
        prefix = f"LAYER_TRANSFER index={i} op={op} requests={requests} bytes={metrics['padded']} elapsed_us="
        check(
            re.fullmatch(prefix.encode() + rb"[1-9]\d*", line),
            "图层回读序号、方式、大小或耗时不符",
        )
        result.append(fields(line, b"LAYER_TRANSFER"))
    return result


def comparison(rows):
    check(len(rows) == 2 * PAIRS, "计时样本不完整")
    pairs = []
    for i in range(PAIRS):
        a, b = rows[2 * i : 2 * i + 2]
        check(a["sha256"] == b["sha256"], "同图对照内容不同")
        times = {f"op{r['transfer']['op']}_us": r["transfer"]["elapsed_us"] for r in (a, b)}
        pairs.append(dict(index=i, first=a["transfer"]["op"], **times))
    measured = pairs[WARMUP:]
    return {
        "warmup_pairs": WARMUP,
        "pairs": pairs,
        "op4_median_us": median(p["op4_us"] for p in measured),
        "op9_median_us": median(p["op9_us"] for p in measured),
        "op9_wins": sum(p["op9_us"] < p["op4_us"] for p in measured),
        "ties": sum(p["op9_us"] == p["op4_us"] for p in measured),
        "requests": sum(r["transfer"]["requests"] for r in rows),
    }


def verify_pixels(log, seed, framebuffer_only, dimensions=DEFAULT, *, compare=False, frames=FRAMES):
    w, h = dimensions
    metrics = layout(dimensions)
    text = log.read_bytes()
    count = PAIRS * 2 if compare else frames
    check(not compare or metrics["blocks"] > 1, "同图对照需要跨块回读")
    reads = transfers(text, metrics, count, compare)
    bound = counters(log, "LAYER_BOUND")
    check(
        bound
        == {
            "same": 1,
            "width": w,
            "height": h,
            "framebuffer_only": int(framebuffer_only),
        },
        "图层设备或属性错误",
    )
    check(
        not any(
            t in text
            for t in (
                b"METAL_MISSING",
                b"LAYER_ERROR",
                b"LAYER_PRESENT_FAILED",
                b"METAL_PRESENT ",
            )
        ),
        "图层接口或提交失败，或走了旧图层显示路径",
    )
    surfaces = [
        fields(t, b"LAYER_SURFACE") for t in text.splitlines() if t.startswith(b"LAYER_SURFACE ")
    ]
    ids = {v["id"] for v in surfaces}
    check(len(ids) == len(surfaces) == 2 and min(ids) > 0, "未使用两张不同的 IOSurface")
    for v in surfaces:
        check(
            v["width"] == w
            and v["height"] == h
            and v["format"] == 80
            and v["stride"] >= 4 * w
            and v.get("bytes", v["stride"] * h) >= v["stride"] * h
            and v["plane"] == v["planes"] == 0
            and v["fourcc"] == 0x42475241
            and v["bpe"] == 4
            and v["tex_usage"] == (4 if framebuffer_only else 0),
            "图层提供的 IOSurface 属性错误",
        )
    copies = re.findall(
        rb"^LAYER_COPY surface=(\d+) bytes="
        + str(4 * w * h).encode()
        + rb" sha256=([0-9a-f]{64})$",
        text,
        re.MULTILINE,
    )
    drawables = re.findall(
        rb"^LAYER_DRAWABLE index=(\d+) class=CAMetalDrawable texture=JKSurfaceTexture id=(\d+)$",
        text,
        re.MULTILINE,
    )
    notifications = re.findall(
        rb"^LAYER_SHOWN index=(\d+) id=(\d+) time=([0-9.]+)$", text, re.MULTILINE
    )
    released = list(map(int, re.findall(rb"^LAYER_RELEASE surface=(\d+)$", text, re.MULTILINE)))
    check(
        len(copies) == len(drawables) == len(notifications) == count,
        "绘制、复制或显示回调次数不符",
    )
    check(len(released) == 2 and set(released) == ids, "表面未完整释放")
    check(
        len({x[1] for x in drawables}) == count
        and sorted((i, d) for i, d, _ in notifications) == sorted(drawables),
        "显示回调与可绘制对象不匹配",
    )
    sequence = [int(k) for k, _ in copies]
    check(
        set(sequence) == ids and all(x != y for x, y in pairwise(sequence)),
        "双缓冲没有交替",
    )
    output = []
    for index, ((sid, h), (order, did)) in enumerate(zip(copies, drawables, strict=True)):
        data = reference(seed, index // 2 if compare else index, dimensions, rgb=False)
        check(
            int(order) == index and hashlib.sha256(data).hexdigest() == h.decode(),
            "Windows 重建像素与 GPU 回读不同",
        )
        output.append(
            {
                "index": index,
                "id": int(did),
                "surface": int(sid),
                "sha256": h.decode(),
                "presented_time": next(
                    float(t) for i, d, t in notifications if i == order and d == did
                ),
            }
        )
    if reads:
        for frame, read in zip(output, reads, strict=True):
            frame["transfer"] = read
        check(
            counters(log, "LAYER_READS")
            == {
                "blocks": metrics["blocks"] * count,
                "bytes": metrics["padded"] * count,
                "chunk": CHUNK,
            },
            "分块回读字节或次数不符",
        )
    result = {
        "surfaces": surfaces,
        "released": released,
        "frames": output,
        "bound": bound,
    }
    if dimensions != DEFAULT:
        result["layout"] = metrics
    if compare:
        check(b"LAYER_FRAME " not in text, "计时组不应进行屏幕采样")
        result["comparison"] = comparison(output)
    return result


def verify_group(folder, cases, entry, node):
    raw = (folder / "host.log").read_bytes().splitlines()
    replies = (folder / "provider.log").read_bytes().splitlines()
    check(
        counters(folder / "provider.log", "LIVE_STOP")["sessions"] == len(cases)
        and counters(folder / "provider.log", "MUX_CLOSED")
        == {"active": 1, "inflight": 1, "queries": len(cases), "guards": 1, "released": 1}
        and not any(t.startswith(b"MUX_CANCEL ") for t in replies),
        "服务退出或回收异常",
    )
    for index, case in enumerate(cases):
        token = 1 + index * 4
        log = folder / case["name"] / "client.log"
        size = tuple(case.get("size", DEFAULT))
        compare = case.get("compare", False)
        output = verify_pixels(log, case["seed"], case["framebuffer_only"], size, compare=compare)
        count = len(output["frames"])
        check(
            counters(log, "METAL_IOGPU") == {"entry": entry, "initialized": 1}
            and counters(log, "METAL_PORT") == {"entry": entry, "api": entry}
            and counters(log, "METAL_POOLED") == {"entry": entry, "parent": node["entry"]}
            and counters(log, "METAL_PROVIDER") == {"entry": node["entry"]},
            "设备或传输归属不同",
        )
        active = [
            fields(t, b"MUX_ACTIVE")
            for t in replies
            if t.startswith(f"MUX_ACTIVE slot={token} ".encode())
        ]
        done = [
            fields(t, b"MUX_DONE")
            for t in replies
            if t.startswith(f"MUX_DONE slot={token} ".encode())
        ]
        check(
            len(active) == len(done) == 1
            and active[0]["seed"] == case["seed"]
            and active[0]["client"] == done[0]["client"] == counters(log, "METAL_APP")["pid"],
            "设备队列与应用不同",
        )
        prefix = f"MUX_TRACE slot={token} ".encode()
        stats = [
            fields(line[len(prefix) :], b"RGFX07")
            for line in raw
            if line.startswith(prefix + b"RGFX07 ")
        ]
        check(len(stats) == 1, "宿主绘制记录缺失")
        host = stats[0]
        service = counters(log, "METAL_SERVICE")

        def record(tag, token=token):
            matches = [
                fields(row, tag) for row in raw if row.startswith(tag + f" token={token} ".encode())
            ]
            check(len(matches) == 1, "宿主队列记录缺失或重复")
            return matches[0]

        sent, release = record(b"LIVE_STREAM"), record(b"LIVE_RELEASE")
        blocks = layout(size)["blocks"] * count
        requests = sum(f.get("transfer", {}).get("requests", 1) for f in output["frames"])
        # 15 个资源各创建、销毁一次，另计关闭。每幅还有一次上传和一次提交。
        controls = 15 * 2 + 1 + count * 2
        payload = sent["up"] - 15 + release["down"] - (1 + PROFILE_BYTES)
        check(
            sent["frames"] == release["frames"] == done[0]["frames"] == 2 + controls + blocks
            and sent["up"] == done[0]["up"]
            and release["down"] == done[0]["down"]
            and release["cancelled"] == 0
            and release["seed"] == case["seed"]
            and done[0]["staged"] == payload + 12 * (controls + requests),
            "宿主、服务和应用统计的请求数或回复块不一致",
        )
        data = log.read_bytes()
        check(
            host["submits"] == host["clears"] == service["commands"] == count
            and host["draws"] == 4 * count
            and host["textures"] == 2
            and host["buffers"] == 3
            and host["libraries"] == host["pipelines"] == 1
            and host["gpu_ns"] == service["gpu_ns"] > 0
            and host["upload"] == service["upload"] == 1040 * count
            and host["readback"] == service["readback"] == layout(size)["padded"] * count
            and service["created"] == service["released"] == 15
            and service["bells"]
            == service["interrupts"]
            == counters(log, "METAL_IRQ")["received"]
            == count
            and counters(log, "METAL_RELEASE")["commands"] == count
            and counters(log, "METAL_PRIVATE_CLOSE") == {"bytes": 393216}
            and data.count(b"METAL_WORK_DONE\n") == 1
            and re.findall(rb"^METAL_(?:EXIT_CLOSE|AUTOCLOSE) commands=(\d+)$", data, re.MULTILINE)
            == [str(count).encode()]
            and b"METAL_UNRELEASED" not in data
            and provider_finished(data),
            "GPU、传输或退出回执不一致",
        )
        if not compare:
            check(
                not case["screen"]["failures"]
                and [f["frame"] for f in case["screen"]["frames"]] == list(range(FRAMES)),
                "实际桌面显示未通过，查看 screen.json",
            )
        case.update(
            verification=output,
            host=host,
            app=active[0],
            completion=done[0],
            requests=requests,
            blocks=blocks,
            service=service,
            client_sha256=digest(log),
        )
    displayed = [c for c in cases if not c.get("compare")]
    hashes = {x["rgb_sha256"] for c in displayed for x in c["screen"]["frames"]}
    check(len(hashes) == len(displayed) * FRAMES, "不同绘制图像出现重复")


def drain_test(g, cfg, root, node, folder):
    folder.mkdir()
    result = {"runs": []}
    with backend(g, cfg, root, node, folder, result) as event:
        for flag, tag, token, seed, n, received, frames in [
            ("--drop-read", b"MUX_CANCEL", 1, 36, 8294400, CHUNK, 20),
            ("--reuse-read", b"MUX_DONE", 5, 53, 2069760, 2069760, 9),
        ]:
            probe = fields(g.read(root + "/gpu-provider", flag).encode(), b"DRAIN_PROBE")
            active = event(b"MUX_ACTIVE")
            done = event(tag)
            check(
                probe
                == {"client": active["client"], "seed": seed, "requested": n, "received": received}
                and done["client"] == active["client"]
                and active["seed"] == seed
                and active["slot"] == done["slot"] == token
                and active["offset"] == 0
                and done["frames"] == frames
                and done["down"] == 1 + PROFILE_BYTES + n + (1 if token == 1 else 11),
                "断连未排空或复用槽位的回读异常",
            )
            result["runs"].append({"probe": probe, "completion": done})
    releases = [
        fields(line, b"LIVE_RELEASE")
        for line in (folder / "host.log").read_bytes().splitlines()
        if line.startswith(b"LIVE_RELEASE ")
    ]
    check(
        result["stop"]["sessions"] == len(releases) == 2
        and counters(folder / "provider.log", "MUX_CLOSED")["released"] == 1,
        "断连测试的会话没有完整释放",
    )
    for i, release in enumerate(releases):
        done = result["runs"][i]["completion"]
        check(
            release["token"] == done["slot"]
            and release["cancelled"] == 1 - i
            and release["down"] == done["down"]
            and release["frames"] == done["frames"],
            "宿主取消或复用记录不符",
        )
    return result


def exercise(g, s, cfg, root, binaries, path, user, login, mode="iokit"):
    node = g.registry("JKVgpuMetal")
    check(not owners(g.ssh) and not exposed(g), "已有窗口或发布节点")
    result = {
        "mode": mode,
        "before": console_ready(g.ssh),
        "window_server": g.read("/usr/bin/pgrep", "-x", "WindowServer"),
        "backend": node,
        "cases": [],
    }
    with staging(g.ssh, s) as tools:
        result["tools"] = build_probes(g, s, tools, path)
        if mode == "display":
            result["initial"] = aqua(g, s, tools, "initial")
        apps = []
        sizes = [DEFAULT, DEFAULT, *WIDE, WIDE[-1]]
        for i, size in enumerate(sizes):
            compare = i == len(sizes) - 1
            seed, only = 36 + 17 * (i % 4), compare or bool(i % 2)
            apps.append(
                package(
                    g.ssh,
                    s,
                    root,
                    binaries,
                    provider=True,
                    native_base=True,
                    seed=seed,
                    check_limits=True,
                    publication=MODES[mode],
                    drawable=True,
                    framebuffer_only=only,
                    drawable_size=None if size == DEFAULT else size,
                    compare_reads=compare,
                )
            )
        with (
            screen(user, login) as capture,
            backend(g, cfg, root, node, path, result),
            publication(g, tools, mode, result) as entry,
        ):
            if mode == "display":
                result["aqua"] = aqua(g, s, tools, "active")
                result["route"] = display_link(result["aqua"], entry)
            for i, app in enumerate(apps):
                compare = i == len(apps) - 1
                case = {
                    "seed": 36 + 17 * (i % 4),
                    "framebuffer_only": compare or bool(i % 2),
                    "compare": compare,
                    "name": "comparison" if compare else f"layer-{i}",
                    "size": sizes[i],
                }
                folder = path / case["name"]
                folder.mkdir()
                if compare:
                    case["seconds"], _ = app_run(g.ssh, s, app, i, folder, lambda: None)
                else:
                    case["screen"] = playback(g, s, app, folder, capture, case["seed"], sizes[i])
                result["cases"].append(case)
                write(path / "progress.json", result)
        if mode == "display":
            result["final"] = aqua(g, s, tools, "final")
            check(
                result["initial"]["framebuffers"] == result["final"]["framebuffers"]
                and result["initial"]["displays"] == result["final"]["displays"]
                and all(
                    counters(path / case["name"] / "client.log", "METAL_DISPLAY") == result["route"]
                    for case in result["cases"]
                ),
                "绘制进程主屏路由或撤销状态不符",
            )
    result["drain"] = drain_test(g, cfg, root, node, path / "drain")
    result["after"] = console_ready(g.ssh)
    check(
        g.read("/usr/bin/pgrep", "-x", "WindowServer") == result["window_server"]
        and not owners(g.ssh)
        and not exposed(g)
        and result["withdrawn"],
        "图形会话状态变化或队列未回收",
    )
    verify_group(path, result["cases"], entry, node)
    print("同图回读", result["cases"][-1]["verification"]["comparison"], flush=True)
    return result


def run(ssh, cfg, user, login, mode="iokit"):
    root = CACHE / datetime.now().strftime("tahoe-drawable-%Y%m%d-%H%M%S-%f")
    root.mkdir()
    print(root, flush=True)
    g = Guest(ssh, login)
    report = {
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(
            ["git", "status", "--porcelain"], cwd=ROOT
        ).strip(),
        "boot_session": g.boot(),
        "vmx": cfg["vmx_pids"],
        "chains": cfg["chains"],
        "reims": REV,
        "host_sha256": digest(HOST),
        "guest": guest_info(ssh),
        "sources": {k: digest(ROOT / "guest-metal" / k) for k in WRAPPERS},
    }
    base = g.read("/usr/bin/mktemp", "-d", "/private/tmp/vgpu-metal-XXXXXXXX")
    check(re.fullmatch(r"/private/tmp/vgpu-metal-[a-zA-Z0-9]{8}", base), "临时目录错误")
    with ssh.open_sftp() as s:
        try:
            exe, binaries, plugin = build(ssh, s, base, root)
            report.update(
                binaries=binaries,
                plugin=plugin,
                build_log_sha256=digest(root / "make.log"),
            )
            with tarfile.open(root / "sources.tar") as tar:
                report["command_sha256"] = {
                    name: hashlib.sha256(tar.extractfile("guest/bundle/" + name).read()).hexdigest()
                    for name in ("src/RgfxCommandObjects.mm", "JKCommands.mm")
                }
            report["display"] = exercise(
                g, s, cfg, exe.rsplit("/", 1)[0], binaries, root, user, login, mode
            )
        finally:
            cleanup(s, base)
    check(
        g.boot() == report["boot_session"]
        and preflight(require_media=False) == cfg
        and digest(HOST) == report["host_sha256"],
        "验收过程中测试机或后端变化",
    )
    write(root / "passed.json", report)
    print("四组 CAMetalLayer 显示与 GPU 校验通过", root, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument("--mode", choices=("iokit", "display"), default="iokit")
    args = parser.parse_args()
    cfg = preflight(require_media=False)
    login = getpass.getpass("Tahoe local account: ")
    with session(cfg, args.user, args.host_key, login=login) as ssh:
        run(ssh, cfg, args.user, login, args.mode)
