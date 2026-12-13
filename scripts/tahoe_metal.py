"""在临时目录构建 Reims 原生 Metal 对象和插件，在独立进程中验收队列与系统枚举。"""

import argparse
import json
import re
import shlex
import stat
import subprocess
import tarfile
from datetime import datetime

from client_test import HOST
from guest_iso import verify_macho
from metal_readback import (
    DRAW_FRAMES,
    DRAW_UPLOAD,
    ROUNDS,
    TEXTURE_FRAMES,
    clears,
    compare,
    rect,
    verify_reply,
)
from prepare_tahoe import CACHE, ROOT, check, digest
from ssh_graphics import BIN, exchange
from tahoe_probe import preflight
from tahoe_ssh import command, guest_info, session

REV = "d06718de7bf23fa45668bd84c056a1ec6045c893"
UPSTREAM = ROOT / "reims-vgpu"
WRAPPERS = ("Queue.mm", "BundleCheck.m", "Makefile", "WindowTransport.hpp")
MAPPING = ROOT / "guest-macos/kernel/JKVgpuBridge"
MAPPED_HEADERS = ("Window.h", "MappedWindow.h")
HEADERS = (
    "UserClientABI",
    "DeviceName",
    "DeferCarry",
    "SurfaceRefill",
    "QueuePublish",
    "BlockTable",
    "RegionMapping",
    "SurfaceBlocks",
    "SurfaceCaches",
    "WindowSpans",
)


def archive(path):
    paths = [
        "guest/bundle/Makefile",
        "guest/bundle/Info.plist",
        "guest/bundle/src",
        "crates/reims-vgpu-graphics/include",
        "crates/reims-vgpu-vulkan/metallibs/depth_denormals.metallib",
        *(f"guest/kext/src/Rgfx{name}.hpp" for name in HEADERS),
    ]
    check(
        subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=UPSTREAM, text=True).strip()
        == REV,
        "上游版本已变化",
    )
    subprocess.run(
        ["git", "archive", "--format=tar", "-o", path, REV, "--", *paths], cwd=UPSTREAM, check=True
    )
    with tarfile.open(path, "a") as tar:
        for name in WRAPPERS:
            dest = "vgpu.mk" if name == "Makefile" else name
            tar.add(ROOT / "guest-metal" / name, "guest/bundle/" + dest, recursive=False)
        for name in MAPPED_HEADERS:
            tar.add(MAPPING / name, "guest/bundle/" + name, recursive=False)
        check(all(m.isfile() or m.isdir() for m in tar.getmembers()), "构建包中出现意外文件类型")


def cleanup(sftp, base):
    check(re.fullmatch(r"/private/tmp/vgpu-metal-[a-zA-Z0-9]{8}", base), "拒绝清理非测试目录")

    def remove(path):
        check(stat.S_ISDIR(sftp.lstat(path).st_mode), "临时目录已变化")
        for entry in sftp.listdir_attr(path):
            check(
                "/" not in entry.filename and entry.filename not in (".", ".."),
                "临时目录内文件名异常",
            )
            item = path + "/" + entry.filename
            if stat.S_ISDIR(entry.st_mode):
                remove(item)
            else:
                sftp.remove(item)
        sftp.rmdir(path)

    remove(base)


def counters(path, prefix):
    lines = [
        line
        for line in path.read_text(encoding="utf8", errors="replace").splitlines()
        if line.startswith(prefix + " ")
    ]
    check(len(lines) == 1, f"{prefix} 计数缺失或重复")
    return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", lines[0])}


def ring_bytes(size, lengths):
    total = 0
    for n in lengths:
        tail = size - total % size
        total += n + (tail if tail < n else 0)
    return total


def validate(run, mode="process"):
    log = run / "client.log"
    if mode == "process":
        pids = counters(log, "REIMS_PROCESSES")
        check(pids["device"] != pids["client"], "进程未分离")
    else:
        lines = log.read_text(encoding="utf8").splitlines()
        check(
            mode in ("ram", "iokit") and lines.count(f"METAL_WINDOW mode={mode} bytes=393216") == 1,
            "所用窗口不符",
        )
        check(("IOKit ABI=1 bytes=393216" in lines) == (mode == "iokit"), "IOKit 映射释放状态不符")
    app = counters(log, "METAL_QUEUE")
    irq = counters(log, "METAL_IRQ")
    service = counters(log, "METAL_SERVICE")
    remote = counters(run / "host.log", "RGFX07")
    rounds = ROUNDS
    textures = counters(log, "METAL_TEXTURE")
    state = counters(log, "METAL_PIPELINE")
    pipeline = counters(run / "host.log", "RGFX07_PIPELINE")
    check(
        state["library_bytes"] == 7094
        and all(state[k] == pipeline[k] for k in ("object", "threads", "resource"))
        and remote["libraries"] == remote["pipelines"] == 1
        and remote["draws"] == DRAW_FRAMES * 4,
        "着色器库、管线反射或绘制次数不同",
    )
    regions = [rect(i) for i in range(TEXTURE_FRAMES)]
    uploads = [((w * 4 + 255) // 256) * 256 * h for _, _, w, h in regions]
    submitted = rounds * 2 + TEXTURE_FRAMES
    copied = sum(1024 + i * 4 for i in range(rounds))
    readback = copied + 65536 * (rounds + TEXTURE_FRAMES)
    clear_count = sum(clears(i) for i in range(TEXTURE_FRAMES))
    check(
        textures["frames"] == textures["surface_reads"] == TEXTURE_FRAMES
        and textures["unchanged"] == uploads.count(0) - clear_count
        and textures["clears"] == remote["clears"] == clear_count
        and textures["upload"] == sum(uploads)
        and textures["checked"] == 65536 * TEXTURE_FRAMES,
        "纹理或 IOSurface 计数不符",
    )
    check(
        app["rounds"] == rounds
        and app["checked"] == (rounds + TEXTURE_FRAMES) * 65536
        and app["scheduled"] == app["completed"] == submitted,
        "Metal 回调或读回计数不符",
    )
    check(
        remote["buffers"] == 2
        and remote["fences"] == 8
        and remote["textures"] == 1
        and remote["submits"] == service["commands"] == submitted,
        "宿主对象或提交计数不符",
    )
    check(
        service["created"] == service["released"] == 13 and service["bells"] > 0,
        "对象未清空或未收到门铃",
    )
    check(0 < service["interrupts"] == irq["received"], "完成线程接收的中断计数不符")
    check(
        remote["upload"] == service["upload"] == copied + sum(uploads) + DRAW_FRAMES * DRAW_UPLOAD
        and remote["readback"] == service["readback"] == readback,
        "跨机数据量不符",
    )
    check(
        remote["gpu_ns"] == service["gpu_ns"] > 0
        and abs(remote["gpu_ns"] - app["gpu_ns"]) <= submitted,
        "Metal 完成时间与宿主 GPU 不符",
    )
    commands = [(112 if i % 2 == 0 else 120) + (16 if i >= 8 else 0) for i in range(2 * rounds)]
    commands.extend(
        504 if clears(i) else 312 if n else 200 for i, n in enumerate(uploads[:-DRAW_FRAMES])
    )
    commands.extend([968] * DRAW_FRAMES)
    check(
        service["submit_bytes"] == ring_bytes(32768, commands)
        and service["complete_bytes"] == ring_bytes(16384, [48] * submitted),
        "共享队列累计字节不符",
    )
    return {
        "application": app,
        "interrupts": irq,
        "device": service,
        "host": remote,
        "texture": textures,
        "pipeline": pipeline,
    }


def build(ssh, sftp, base, folder):
    dest = base + "/guest/bundle"
    src = folder / "sources.tar"
    archive(src)
    sftp.put(str(src), base + "/sources.tar")

    def sha(path):
        return command(ssh, ["/usr/bin/shasum", "-a", "256", path]).decode().split()[0]

    check(sha(base + "/sources.tar") == digest(src), "构建包摘要不符")
    command(ssh, ["/usr/bin/tar", "-xf", base + "/sources.tar", "-C", base])
    make = ["/usr/bin/make", "-C", dest, "-f", "vgpu.mk", "-j", "4", "vgpu-metal"]
    stdin, output, _ = ssh.exec_command(shlex.join(make) + " 2>&1", timeout=300)
    stdin.close()
    with (folder / "make.log").open("xb") as log:
        while chunk := output.read(16384):
            log.write(chunk)
    check(output.channel.recv_exit_status() == 0, f"客体构建失败，见 {folder}")
    binaries = {}
    out = dest + "/build/"
    for name in [
        "metal-queue",
        "bundle-check",
        "Reims.bundle/Contents/Info.plist",
        "Reims.bundle/Contents/MacOS/reims-graphics",
    ]:
        path = folder / name
        path.parent.mkdir(parents=True, exist_ok=True)
        sftp.get(out + name, str(path))
        binaries[name] = digest(path)
        check(sha(out + name) == binaries[name], "取回的构建产物摘要不符")
    exe = BIN / "vgpu-guest"
    verify_macho(exe.read_bytes())
    sftp.put(str(exe), out + "vgpu-guest")
    sftp.chmod(out + "vgpu-guest", 0o700)
    check(sha(out + "vgpu-guest") == digest(exe), "设备服务摘要不符")
    binaries["vgpu-guest"] = digest(exe)
    plugin = json.loads(command(ssh, [out + "bundle-check", out + "Reims.bundle"]))
    check(
        plugin["class"] == "RgfxMetalDevice"
        and plugin["superclass"] == "IOGPUMetalDevice"
        and plugin["metal_protocol"],
        "插件主类不符",
    )
    print("bundle", plugin, flush=True)
    return out + "vgpu-guest", binaries, plugin


def run_queue(ssh, folder, exe, mode, seed=None, window_check=None):
    command_mode = "--metal-queue" if mode == "process" else f"--{mode}-window"
    if window_check:
        check(mode == "iokit", "显示验收要求真实 IOKit 窗口")
        command_mode = "--iokit-present"
    reply = bytearray()
    stats = exchange(
        ssh,
        folder,
        exe,
        [],
        mode=command_mode,
        seed=seed,
        reply=reply,
        on_line=window_check.observe if window_check else None,
    )
    stats.update(verify_reply(reply, stats["seed"], textures=TEXTURE_FRAMES))
    queue = validate(folder, mode)
    check(stats["pipeline"] == queue["pipeline"], "回传管线反射与宿主日志不同")
    hashes = re.findall(
        r"^METAL_IOSURFACE sha256=([0-9a-f]{64})$",
        (folder / "client.log").read_text(encoding="utf8"),
        re.MULTILINE,
    )
    check(hashes == [stats["texture_sha256"]], "IOSurface 逐行摘要与 Windows GPU 纹理读回不同")
    queue["iosurface_sha256"] = hashes[0]
    check(stats["gpu_ns"] == queue["host"]["gpu_ns"], "从逐条完成事件重算的 GPU 时间不同")
    return stats, queue


def check_missing_driver(ssh, native):
    registered = command(ssh, ["/usr/sbin/ioreg", "-r", "-c", "JKVgpuBridge", "-d", "1"])
    if registered.strip():
        return {"registered": True, "tested": False}
    inp, out, err = ssh.exec_command(shlex.join([native, "--iokit-window"]), timeout=15)
    inp.close()
    data = out.read()
    message = err.read().decode(errors="replace").strip()
    rc = out.channel.recv_exit_status()
    check(
        rc == 3 and not data and message == "JKVgpuBridge 未注册",
        "驱动缺失时客户端必须在发送命令前退出",
    )
    return {
        "registered": False,
        "tested": True,
        "return_code": rc,
        "message": message,
        "sent": len(data),
    }


def exercise(ssh, cfg, *, iokit=False, display=None):
    check(not display or iokit, "桌面显示验收要求 IOKit 驱动")
    folder = CACHE / datetime.now().strftime("tahoe-metal-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    report = {
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(
            ["git", "status", "--porcelain"], cwd=ROOT
        ).strip(),
        "reims_revision": REV,
        "guest": guest_info(ssh),
        "sdk": command(ssh, ["/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-version"])
        .decode()
        .strip(),
        "host_sha256": digest(HOST),
        "sources": {name: digest(ROOT / "guest-metal" / name) for name in WRAPPERS},
        "window_headers": {name: digest(MAPPING / name) for name in MAPPED_HEADERS},
    }
    base = (
        command(ssh, ["/usr/bin/mktemp", "-d", "/private/tmp/vgpu-metal-XXXXXXXX"]).decode().strip()
    )
    check(re.fullmatch(r"/private/tmp/vgpu-metal-[a-zA-Z0-9]{8}", base), "临时目录异常")
    with ssh.open_sftp() as sftp:
        try:
            exe, report["binaries"], report["plugin"] = build(ssh, sftp, base, folder)
            report["build_log_sha256"] = digest(folder / "make.log")
            report["transport"], report["queue"] = run_queue(ssh, folder / "queue", exe, "process")
            print(report["queue"], flush=True)
            report["windows"] = {}
            native = exe.rsplit("/", 1)[0] + "/metal-queue"
            report["driver_preflight"] = check_missing_driver(ssh, native)
            check(
                not iokit or report["driver_preflight"]["registered"],
                "需要已注册的 JKVgpuBridge 服务",
            )
            for mode in ("ram", "iokit") if iokit else ("ram",):
                location = folder / ("window-" + mode)
                seed = report["transport"]["seed"]
                if mode == "iokit" and display:
                    from vm_screen import WindowCheck, screen

                    with screen(*display) as capture:
                        trial = WindowCheck(capture, seed)
                        transport, window = run_queue(ssh, location, native, mode, seed, trial)
                        report["presentation"] = trial.result()
                else:
                    transport, window = run_queue(ssh, location, native, mode, seed)
                compare(report["transport"], transport)
                report["windows"][mode] = {"queue": window, "transport": transport}
                print(mode, window, flush=True)
        finally:
            cleanup(sftp, base)
    check(preflight(require_media=False) == cfg, "测试期间网络、进程或磁盘链变化")
    (folder / "passed.json").write_text(
        json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf8", newline="\n"
    )
    print("Metal 原生队列验收通过", folder, flush=True)
    return folder


if __name__ == "__main__":
    import getpass
    import sys

    parser = argparse.ArgumentParser()
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument("--present", action="store_true", help="在 IOKit 路径额外核验桌面实际显示")
    parser.add_argument(
        "--iokit", action="store_true", help="额外要求 IOKit 驱动窗口通过原生 Metal 回调验收"
    )
    options = parser.parse_args()
    check(sys.stdin.isatty(), "请在终端中输入测试机本地密码")
    check(not options.present or options.iokit, "显示验收需要 --iokit")
    config = preflight(require_media=False)
    login = getpass.getpass("Tahoe local account: ") if options.present else None
    with session(config, options.user, options.host_key, login=login) as client:
        display = (options.user, login) if options.present else None
        exercise(client, config, iokit=options.iokit, display=display)
