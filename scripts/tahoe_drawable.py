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

from client_test import HOST
from metal_readback import DRAW_START, FRAME, paint
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import MODES, backend, build_probes, exposed, publication
from tahoe_driver import Guest, staging, write
from tahoe_metal import REV, WRAPPERS, build, cleanup, console_ready, counters
from tahoe_multiplex import fields, owners
from tahoe_probe import preflight
from tahoe_ssh import guest_info, session
from vm_screen import WindowCheck, expected_rgb, screen
from vmnet_metal import package, provider_finished

FRAMES = 6


def playback(g, s, app, path, capture, seed):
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
        with (path / "client.log").open("xb") as rec, s.open(log, "rb", bufsize=0) as stream:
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
                        check(0 <= index < FRAMES and size in (256, 512), "画面编号或大小不符")
                        try:
                            pixels = expected_rgb(seed, DRAW_START + index, size)
                            sample = trial.sample(index, x, y, size, size, pixels)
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
    result = {"seconds": round(time.monotonic() - begin, 5), "frames": frames, "failures": failures}
    write(path / "screen.json", result)
    return result


def verify_pixels(log, seed, framebuffer_only):
    text = log.read_bytes()
    bound = counters(log, "LAYER_BOUND")
    check(
        bound
        == {"same": 1, "width": 128, "height": 128, "framebuffer_only": int(framebuffer_only)},
        "图层设备或属性错误",
    )
    check(
        not any(
            t in text
            for t in (b"METAL_MISSING", b"LAYER_ERROR", b"LAYER_PRESENT_FAILED", b"METAL_PRESENT ")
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
            v["width"] == v["height"] == 128
            and v["format"] == 80
            and v["stride"] >= 512
            and v["plane"] == v["planes"] == 0
            and v["fourcc"] == 0x42475241
            and v["bpe"] == 4
            and v["tex_usage"] == (4 if framebuffer_only else 0),
            "图层提供的 IOSurface 属性错误",
        )
    copies = re.findall(
        rb"^LAYER_COPY surface=(\d+) bytes=65536 sha256=([0-9a-f]{64})$", text, re.MULTILINE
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
        len(copies) == len(drawables) == len(notifications) == FRAMES,
        "绘制、复制或显示回调次数不符",
    )
    check(len(released) == 2 and set(released) == ids, "表面未完整释放")
    check(
        len({x[1] for x in drawables}) == FRAMES
        and sorted((i, d) for i, d, _ in notifications) == drawables,
        "显示回调与可绘制对象不匹配",
    )
    sequence = [int(k) for k, _ in copies]
    check(
        set(sequence) == ids and all(x != y for x, y in pairwise(sequence)),
        "双缓冲没有交替",
    )
    output = []
    for index, ((sid, h), (order, did)) in enumerate(zip(copies, drawables, strict=True)):
        data = bytearray(FRAME)
        paint(data, seed, DRAW_START + index)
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
    return {"surfaces": surfaces, "released": released, "frames": output, "bound": bound}


def verify_group(folder, cases, entry, node):
    raw = (folder / "host.log").read_bytes().splitlines()
    replies = (folder / "provider.log").read_bytes().splitlines()
    for index, case in enumerate(cases):
        token = 1 + index * 4
        log = folder / case["name"] / "client.log"
        output = verify_pixels(log, case["seed"], case["framebuffer_only"])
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
        check(
            host["submits"] == host["clears"] == service["commands"] == FRAMES
            and host["draws"] == 4 * FRAMES
            and host["textures"] == 2
            and host["buffers"] == 3
            and host["libraries"] == host["pipelines"] == 1
            and host["gpu_ns"] == service["gpu_ns"] > 0
            and host["upload"] == service["upload"] == 1040 * FRAMES
            and host["readback"] == service["readback"] == FRAME * FRAMES
            and service["created"] == service["released"] == 15
            and service["bells"] == FRAMES
            and counters(log, "METAL_RELEASE")["commands"] == FRAMES
            and provider_finished(log.read_bytes()),
            "GPU、传输或退出回执不一致",
        )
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
            service=service,
            client_sha256=digest(log),
        )
    hashes = {x["rgb_sha256"] for c in cases for x in c["screen"]["frames"]}
    check(len(hashes) == len(cases) * FRAMES, "不同绘制图像出现重复")


def exercise(g, s, cfg, root, binaries, path, user, login):
    node = g.registry("JKVgpuMetal")
    check(not owners(g.ssh) and not exposed(g), "已有窗口或发布节点")
    result = {
        "before": console_ready(g.ssh),
        "window_server": g.read("/usr/bin/pgrep", "-x", "WindowServer"),
        "backend": node,
        "cases": [],
    }
    with staging(g.ssh, s) as tools:
        result["tools"] = build_probes(g, s, tools, path)
        apps = []
        for seed, only in [(36, False), (53, True)]:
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
                    publication=MODES["iokit"],
                    drawable=True,
                    framebuffer_only=only,
                )
            )
        with (
            screen(user, login) as capture,
            backend(g, cfg, root, node, path, result),
            publication(g, tools, "iokit", result) as entry,
        ):
            for i, app in enumerate(apps):
                case = {"seed": 36 + 17 * i, "framebuffer_only": bool(i), "name": f"layer-{i}"}
                folder = path / case["name"]
                folder.mkdir()
                case["screen"] = playback(g, s, app, folder, capture, case["seed"])
                result["cases"].append(case)
                write(path / "progress.json", result)
    result["after"] = console_ready(g.ssh)
    check(
        g.read("/usr/bin/pgrep", "-x", "WindowServer") == result["window_server"]
        and not owners(g.ssh)
        and not exposed(g)
        and result["withdrawn"],
        "图形会话状态变化或队列未回收",
    )
    verify_group(path, result["cases"], entry, node)
    return result


def run(ssh, cfg, user, login):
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
                binaries=binaries, plugin=plugin, build_log_sha256=digest(root / "make.log")
            )
            with tarfile.open(root / "sources.tar") as tar:
                report["command_sha256"] = {
                    name: hashlib.sha256(tar.extractfile("guest/bundle/" + name).read()).hexdigest()
                    for name in ("src/RgfxCommandObjects.mm", "JKCommands.mm")
                }
            report["display"] = exercise(
                g, s, cfg, exe.rsplit("/", 1)[0], binaries, root, user, login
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
    print("两组 CAMetalLayer 显示与 GPU 校验通过", root, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    args = parser.parse_args()
    cfg = preflight(require_media=False)
    login = getpass.getpass("Tahoe local account: ")
    with session(cfg, args.user, args.host_key, login=login) as ssh:
        run(ssh, cfg, args.user, login)
