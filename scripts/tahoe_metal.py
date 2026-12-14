"""在临时目录构建 Reims 原生 Metal 对象和插件，在独立进程中验收队列与系统枚举。"""

import argparse
import io
import json
import plistlib
import re
import shlex
import stat
import statistics
import subprocess
import tarfile
from datetime import datetime

import metal_batch
import metal_resident
from client_test import HOST
from guest_iso import verify_macho
from metal_readback import (
    DRAW_FRAMES,
    DRAW_UPLOAD,
    RESOURCE_CHECKED,
    RESOURCE_COMMANDS,
    RESOURCE_UPLOAD,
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
WRAPPERS = (
    "Queue.mm",
    "Workload.h",
    "QueueMain.mm",
    "PortApp.mm",
    "Device.mm",
    "JKMetalSession.h",
    "JKWindow.plist",
    "JKIOGPU.plist",
    "BundleCheck.m",
    "Makefile",
    "WindowTransport.hpp",
    "WindowResources.hpp",
    "VMnet.hpp",
    "Provider.cpp",
    "ProviderLink.hpp",
    "Multiplex.hpp",
    "Profile.hpp",
)
MAPPING = ROOT / "guest-macos/kernel/JKVgpuBridge"
ACCEL_HEADER = MAPPING.parent / "JKVgpuAccelerator/Accelerator.h"
METAL_HEADER = MAPPING.parent / "JKVgpuMetal/MetalNode.h"
CATALOG_HEADER = MAPPING.parent / "JKVgpuCatalog/Catalog.h"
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


def drawable_source(source):
    # 只扩展本项目编译的命令缓冲，保留原始 Reims.bundle 作对照。
    anchor = b'#import "RgfxCommandObjects.h"'
    present = b"\tRgfxCommandQueue *queue = _queue;\n\t[queue rgfxNotePresents];"
    limit = b"- (NSUInteger)maxCommandBufferCount\n{\n\treturn _maxCount;\n}"
    check(source.count(limit) == 1, "上游队列配额实现已变化")
    # 资源先创建时已分配首条队列，第一次交给应用前按请求设置在途配额。
    source = source.replace(
        limit,
        limit
        + b"""
- (void)jkSetUnclaimedLimit:(NSUInteger)count
{
    _maxCount = count;
    _slots = dispatch_semaphore_create(static_cast<long>(count));
}
""",
    )
    check(source.count(anchor) == 1 and source.count(present) == 1, "上游命令缓冲结构已变化")
    return source.replace(
        anchor,
        anchor
        + b"\nextern bool jkPresent(id<MTLCommandBuffer>, id<MTLDrawable>, void (^)(id<MTLDrawable>));",
    ).replace(present, b"\tif (jkPresent(self, drawable, present))\n\t\treturn;\n" + present)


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
        raw = subprocess.check_output(
            ["git", "show", REV + ":guest/bundle/src/RgfxCommandObjects.mm"], cwd=UPSTREAM
        )
        patched = drawable_source(raw)
        meta = tarfile.TarInfo("guest/bundle/JKCommands.mm")
        meta.size, meta.mode, meta.mtime = len(patched), 0o644, int(path.stat().st_mtime)
        tar.addfile(meta, io.BytesIO(patched))
        for name in WRAPPERS:
            dest = "vgpu.mk" if name == "Makefile" else name
            tar.add(ROOT / "guest-metal" / name, "guest/bundle/" + dest, recursive=False)
        for name in MAPPED_HEADERS:
            tar.add(MAPPING / name, "guest/bundle/" + name, recursive=False)
        tar.add(ACCEL_HEADER, "guest/bundle/Accelerator.h", recursive=False)
        tar.add(METAL_HEADER, "guest/bundle/MetalNode.h", recursive=False)
        tar.add(CATALOG_HEADER, "guest/bundle/Catalog.h", recursive=False)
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
            mode in ("ram", "iokit", "accelerator", "pooled")
            and lines.count(f"METAL_WINDOW mode={mode} bytes=393216") == 1,
            "所用窗口不符",
        )
        check(
            ("IOKit ABI=1 bytes=393216" in lines) == (mode in ("iokit", "accelerator")),
            "IOKit 映射释放状态不符",
        )
        if mode == "pooled":
            check(
                lines.count("METAL_PRIVATE_CLOSE bytes=393216") == 1
                and not any(line.startswith("METAL_ACCELERATOR ") for line in lines),
                "独立进程重复占用驱动窗口或未释放本地队列",
            )
    accelerator = None
    if mode in ("accelerator", "pooled"):
        accelerator = counters(log, "METAL_POOLED" if mode == "pooled" else "METAL_ACCELERATOR")
        check(
            (mode == "pooled" or accelerator["type"] == 0x4A4B0001)
            and accelerator["entry"] != accelerator["parent"]
            and min(accelerator["entry"], accelerator["parent"]) > 0,
            "加速器端口来源错误",
        )
    app = counters(log, "METAL_QUEUE")
    irq = counters(log, "METAL_IRQ")
    service = counters(log, "METAL_SERVICE")
    remote = counters(run / "host.log", "RGFX07")
    batch = counters(run / "host.log", "RGFX07_BATCH")
    image_batch = counters(run / "host.log", "RGFX07_IMAGE_BATCH")
    resident = counters(log, "METAL_RESIDENT")
    check(
        resident["rounds"] == metal_resident.ROUNDS
        and resident["writes"] == metal_resident.WRITE_COUNT
        and resident["reads"] == metal_resident.READ_COUNT
        and resident["checked"] == metal_resident.READBACK
        and resident["elapsed_us"] > 0,
        "驻留纹理计数或耗时错误",
    )
    if mode != "process":
        local = counters(log, "METAL_BATCH")
        check(
            all(local[k] == batch[k] for k in ("groups", "commands", "peak")),
            "客体与宿主批次统计不符",
        )
    check(
        batch["bells"] == batch["groups"]
        and batch["commands"]
        <= metal_batch.COUNT + metal_resident.WRITE_COUNT + metal_resident.READ_COUNT,
        "批次通知次数或命令数不符",
    )
    asynchronous = counters(log, "METAL_ASYNC")
    check(
        asynchronous["bursts"] == metal_batch.BURSTS
        and asynchronous["lanes"] == metal_batch.LANES
        and asynchronous["upload"] == metal_batch.UPLOAD
        and asynchronous["checked"] == metal_batch.READBACK
        and asynchronous["elapsed_us"] > 0,
        "异步提交计数不符",
    )
    caps = counters(log, "METAL_CAPS")
    check(caps == counters(run / "host.log", "RGFX07_DEVICE"), "客体与宿主设备能力头不符")
    api = counters(log, "METAL_DEVICE")
    lines = log.read_text(encoding="utf8").splitlines()
    names = [s.removeprefix("METAL_NAME ") for s in lines if s.startswith("METAL_NAME ")]
    hashes = [
        s.removeprefix("METAL_PROFILE sha256=") for s in lines if s.startswith("METAL_PROFILE ")
    ]
    check(len(names) == len(hashes) == 1, "设备名称或摘要缺失")
    rounds = ROUNDS
    textures = counters(log, "METAL_TEXTURE")
    state = counters(log, "METAL_PIPELINE")
    pipeline = counters(run / "host.log", "RGFX07_PIPELINE")
    check(
        state["library_bytes"] == 7094
        and all(state[k] == pipeline[k] for k in ("object", "threads", "resource"))
        and remote["libraries"] == remote["pipelines"] == 1
        and remote["draws"] == DRAW_FRAMES * 4 + metal_resident.DRAWS,
        "着色器库、管线反射或绘制次数不同",
    )
    regions = [rect(i) for i in range(TEXTURE_FRAMES)]
    uploads = [((w * 4 + 255) // 256) * 256 * h for _, _, w, h in regions]
    resources = counters(log, "METAL_RESOURCES")
    buffers = counters(log, "METAL_BUFFERS")
    images = counters(log, "METAL_IMAGES")
    check(
        resources == {"commands": len(RESOURCE_COMMANDS), "checked": RESOURCE_CHECKED}
        and buffers == {"peak": 8, "reused": 6144, "copied": 8192}
        and images == {"peak": 4, "replaced": 1, "writes": 5, "reads": 12},
        "多资源对象或回读计数不符",
    )
    submitted = rounds * 2 + TEXTURE_FRAMES + len(RESOURCE_COMMANDS) + metal_batch.COUNT
    submitted += metal_resident.WRITE_COUNT + metal_resident.READ_COUNT
    copied = sum(1024 + i * 4 for i in range(rounds))
    readback = copied + 65536 * (rounds + TEXTURE_FRAMES) + RESOURCE_CHECKED + metal_batch.READBACK
    readback += metal_resident.READBACK
    clear_count = sum(clears(i) for i in range(TEXTURE_FRAMES))
    check(
        textures["frames"] == textures["surface_reads"] == TEXTURE_FRAMES
        and textures["unchanged"] == uploads.count(0) - clear_count
        and textures["clears"] == clear_count
        and remote["clears"] == clear_count + metal_resident.RENDERS
        and textures["upload"] == sum(uploads)
        and textures["checked"] == 65536 * TEXTURE_FRAMES,
        "纹理或 IOSurface 计数不符",
    )
    check(
        app["rounds"] == rounds
        and app["checked"]
        == (rounds + TEXTURE_FRAMES) * 65536
        + RESOURCE_CHECKED
        + metal_batch.READBACK
        + metal_resident.READBACK
        and app["scheduled"] == app["completed"] == submitted,
        "Metal 回调或读回计数不符",
    )
    check(
        remote["buffers"] == 11
        and remote["fences"] == 8
        and remote["textures"] == 6 + metal_resident.SLOTS
        and remote["submits"] == service["commands"] == submitted,
        "宿主对象或提交计数不符",
    )
    check(
        service["created"] == service["released"] == 27 + metal_resident.SLOTS
        and service["bells"] > 0,
        "对象未清空或未收到门铃",
    )
    check(0 < service["interrupts"] == irq["received"], "完成线程接收的中断计数不符")
    check(
        remote["upload"]
        == service["upload"]
        == copied
        + sum(uploads)
        + DRAW_FRAMES * DRAW_UPLOAD
        + RESOURCE_UPLOAD
        + metal_batch.UPLOAD
        + metal_resident.UPLOAD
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
    commands.extend(RESOURCE_COMMANDS)
    commands.extend(metal_batch.COMMANDS)
    commands.extend(metal_resident.commands())
    check(
        service["submit_bytes"] == ring_bytes(32768, commands)
        and service["complete_bytes"] == ring_bytes(16384, [48] * submitted),
        "共享队列累计字节不符",
    )
    return {
        "application": app,
        "async": asynchronous,
        "resident": resident,
        "image_batch": image_batch,
        "batch": batch,
        "interrupts": irq,
        "device": service,
        "host": remote,
        "texture": textures,
        "resources": {**resources, "buffers": buffers, "images": images},
        "pipeline": pipeline,
        "accelerator": accelerator,
        "metal_device": {"device": api, "name": names[0], "caps": caps, "sha256": hashes[0]},
    }


def make_guest(ssh, sftp, base, folder, *, service=False):
    dest = base + "/guest/bundle"
    src = folder / "sources.tar"
    archive(src)
    sftp.put(str(src), base + "/sources.tar")

    def sha(path):
        return command(ssh, ["/usr/bin/shasum", "-a", "256", path]).decode().split()[0]

    check(sha(base + "/sources.tar") == digest(src), "构建包摘要不符")
    command(ssh, ["/usr/bin/tar", "-xf", base + "/sources.tar", "-C", base])
    target = "vgpu-service" if service else "vgpu-metal"
    make = ["/usr/bin/make", "-C", dest, "-f", "vgpu.mk", "-j", "4", target]
    stdin, output, _ = ssh.exec_command(shlex.join(make) + " 2>&1", timeout=300)
    stdin.close()
    with (folder / "make.log").open("xb") as log:
        while chunk := output.read(16384):
            log.write(chunk)
    check(output.channel.recv_exit_status() == 0, f"客体构建失败，见 {folder}")
    return dest + "/build/"


def build(ssh, sftp, base, folder):
    out = make_guest(ssh, sftp, base, folder)

    def sha(path):
        return command(ssh, ["/usr/bin/shasum", "-a", "256", path]).decode().split()[0]

    binaries = {}
    for name in [
        "metal-queue",
        "port-app",
        "gpu-provider",
        "bundle-check",
        "JKWindow.bundle/Contents/Info.plist",
        "JKWindow.bundle/Contents/MacOS/JKWindow",
        "JKIOGPU.bundle/Contents/Info.plist",
        "JKIOGPU.bundle/Contents/MacOS/JKIOGPU",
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
    symbols = command(ssh, ["/usr/bin/xcrun", "nm", out + "metal-queue"])
    check(
        b"Rgfx" not in symbols and b"_IOServiceOpen" not in symbols,
        "Metal 测试应用仍直接依赖设备实现",
    )
    port_client = (folder / "port-app").read_bytes()
    check(
        b"initWithAcceleratorPort:\0" in port_client
        and not any(
            symbol + b"\0" in port_client
            for symbol in (
                b"newDeviceAtAddress:host:accelerator:",
                b"sessionSeed",
                b"endSession",
                b"runMode:work:",
                b"_IOServiceOpen",
                b"_IOConnectMapMemory64",
                b"_socket",
                b"_accept",
                b"_bind",
            )
        ),
        "端口应用依赖测试会话工厂、传输或映射入口",
    )
    symbols = command(
        ssh, ["/usr/bin/xcrun", "nm", out + "JKWindow.bundle/Contents/MacOS/JKWindow"]
    )
    for symbol in (
        b"_OBJC_CLASS_$_JKWindowDevice",
        b"_OBJC_CLASS_$_RgfxCommandQueue",
        b"_IOServiceOpen",
    ):
        check(symbol in symbols, f"独立设备插件缺少 {symbol.decode()}")
    candidate = out + "JKIOGPU.bundle/Contents/MacOS/JKIOGPU"
    native_symbols = command(ssh, ["/usr/bin/xcrun", "nm", candidate])
    deps = command(ssh, ["/usr/bin/xcrun", "otool", "-L", candidate])
    check(
        b"_OBJC_CLASS_$_JKIOGPUDevice" in native_symbols
        and b"_OBJC_CLASS_$_IOGPUMetalDevice" in native_symbols
        and b"IOGPU.framework/Versions/A/IOGPU" in deps,
        "兼容插件没有使用 IOGPU 基类",
    )
    plugin = json.loads(command(ssh, [out + "bundle-check", out + "Reims.bundle"]))
    check(
        plugin["class"] == "RgfxMetalDevice"
        and plugin["superclass"] == "IOGPUMetalDevice"
        and plugin["metal_protocol"],
        "插件主类不符",
    )
    print("bundle", plugin, flush=True)
    return out + "vgpu-guest", binaries, plugin


def run_queue(ssh, folder, exe, mode, seed=None, window_check=None, *, serial=False):
    command_mode = "--metal-queue" if mode == "process" else f"--{mode}-window"
    if window_check:
        check(mode in ("iokit", "accelerator"), "显示验收要求真实 IOKit 窗口")
        command_mode = f"--{mode}-present"
    if serial:
        check(mode in ("iokit", "accelerator") and not window_check, "逐条对照要求驱动窗口")
        command_mode = f"--{mode}-serial"
    reply = bytearray()
    requests = bytearray()
    stats = exchange(
        ssh,
        folder,
        exe,
        [],
        mode=command_mode,
        seed=seed,
        reply=reply,
        requests=requests,
        on_line=window_check.observe if window_check else None,
    )
    stats["batch"] = metal_batch.inspect_requests(requests)
    return validate_exchange(folder, mode, stats, reply, serial=serial or mode == "process")


def validate_exchange(folder, mode, stats, reply, *, serial=False):
    stats.update(
        verify_reply(
            reply,
            stats["seed"],
            textures=TEXTURE_FRAMES,
            with_device=True,
            resources=True,
            bursts=True,
            resident=True,
        )
    )
    queue = validate(folder, mode)
    batch = stats["batch"]
    check(batch["images"] == queue["image_batch"], "纹理批次与宿主实测不符")
    if not serial:
        images = batch["images"]
        check(
            images["textures"] > images["writes_only"] > images["renders"] > 0,
            "未同时合并纹理上传、渲染与回读",
        )
    check(
        all(
            batch[key] == queue["batch"][key]
            for key in ("groups", "commands", "peak", "upload", "readback")
        ),
        "批次报文与宿主批次计数不同",
    )
    check(
        batch["groups"] == 0 if serial else batch["groups"] > 0 and batch["peak"] >= 2,
        "实际提交方式与测试模式不符",
    )
    expected_id = stats["profile"]["device"]["id"]
    if queue["accelerator"]:
        expected_id = queue["accelerator"]["entry"]
    expected_device = {**stats["profile"]["device"], "id": expected_id}
    check(
        queue["metal_device"]["device"] == expected_device
        and all(
            stats["profile"][k] == v for k, v in queue["metal_device"].items() if k != "device"
        ),
        "Metal API 的设备名称、线程规模、能力表或摘要与宿主返回数据不同",
    )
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


def check_accelerator(ssh, native):
    rows = command(ssh, ["/usr/sbin/ioreg", "-r", "-c", "JKVgpuAccelerator", "-d", "1"])
    if rows.strip():
        return {"attached": True, "tested_missing": False}
    inp, out, err = ssh.exec_command(shlex.join([native, "--accelerator-window"]), timeout=15)
    inp.close()
    data = out.read()
    message = err.read().decode(errors="replace").strip()
    rc = out.channel.recv_exit_status()
    check(
        rc == 3 and not data and message == "JKVgpuAccelerator 未附加",
        "加速器缺失时不应发出命令或退回普通桥接窗口",
    )
    return {
        "attached": False,
        "tested_missing": True,
        "return_code": rc,
        "sent": len(data),
        "message": message,
    }


def test_old_base(ssh, exe, folder, entry):
    root = exe.rsplit("/", 1)[0]
    source, out, err = ssh.exec_command(
        shlex.join([root + "/port-app", "--expect-decline", root + "/JKIOGPU.bundle"]), timeout=45
    )
    source.close()
    payload = out.read()
    text = err.read()
    rc = out.channel.recv_exit_status()
    log = folder / "old-base.log"
    log.write_bytes(text)
    lines = text.decode(errors="replace").splitlines()
    check(
        rc == 0
        and not payload
        and lines.count("METAL_CLASS name=JKIOGPUDevice base=IOGPUMetalDevice") == 1
        and lines.count(f"METAL_IOGPU entry={entry} initialized=0") == 1
        and lines.count(f"METAL_DECLINE entry={entry}") == 1
        and not any(line.startswith("VMNET_READY") for line in lines),
        f"旧端口对照结果变化，见 {log}",
    )
    return {
        "entry": entry,
        "initialized": False,
        "class": "JKIOGPUDevice",
        "exit": rc,
        "log_sha256": digest(log),
    }


def console_ready(ssh):
    root = plistlib.loads(command(ssh, ["/usr/sbin/ioreg", "-a", "-l", "-d", "1"]))
    seats = [
        seat
        for seat in root.get("IOConsoleUsers", [])
        if seat.get("kCGSSessionOnConsoleKey") and seat.get("kCGSessionLoginDoneKey")
    ]
    check(len(seats) == 1, "没有唯一的已登录桌面，不能检查屏幕输出")
    check(not seats[0].get("CGSSessionScreenIsLocked"), "Tahoe 桌面已锁屏，屏幕输出测试不能开始")
    return {"logged_in": True, "locked": False}


def standalone_app(
    ssh, sftp, cfg, folder, exe, report, display, *, port_only=False, native_node=None
):
    import vmnet_metal
    from vm_screen import WindowCheck, screen

    mode = report["presentation_mode"]
    seed = report["transport"]["seed"]
    before = console_ready(ssh)
    location = folder / ("iogpu" if native_node else "port" if port_only else "desktop")
    expected_node = native_node or report["windows"][mode]["queue"]["accelerator"]
    entry = expected_node["entry"] if port_only else None
    failures = []
    with screen(*display) as capture:
        trial = WindowCheck(capture, seed)

        def observe(line):
            if failures:
                return
            try:
                trial.observe(line)
            except (ValueError, RuntimeError) as error:
                failures.append(str(error))

        stats, reply = vmnet_metal.execute(
            ssh,
            sftp,
            cfg,
            exe,
            report["binaries"],
            location,
            mode,
            seed,
            observe,
            port_entry=entry,
            native_base=bool(native_node),
        )
    transport, queue = validate_exchange(location, mode, stats, reply)
    if port_only:
        log = location / "client.log"
        port = counters(log, "METAL_PORT")
        lines = log.read_text(encoding="utf8").splitlines()
        at_exit = any(line.startswith("METAL_EXIT_CLOSE ") for line in lines)
        closed = counters(log, "METAL_EXIT_CLOSE" if at_exit else "METAL_AUTOCLOSE")
        released = counters(log, "METAL_RELEASE")
        check(
            port["entry"] == port["api"] == entry == queue["metal_device"]["device"]["id"],
            "端口和 API 返回的设备编号不一致",
        )
        check(
            closed["commands"] == released["commands"] == queue["application"]["completed"]
            and (
                released["released"] == 1 or (native_node and at_exit and released["released"] == 0)
            )
            and (native_node or not at_exit),
            "设备未释放或队列未收尾",
        )
        queue["port"] = {**port, **released, "closed_by": "exit" if at_exit else "dealloc"}
        if native_node:
            check(
                lines.count("METAL_CLASS name=JKIOGPUDevice base=IOGPUMetalDevice") == 1,
                "未使用 IOGPU 子类",
            )
            info = counters(log, "METAL_IOGPU")
            check(info == {"entry": entry, "initialized": 1}, "IOGPU 父类没有成功初始化")
            queue["iogpu"] = info
        else:
            check(
                lines.count("METAL_CLASS name=JKWindowDevice base=NSObject") == 1,
                "旧版端口对照插件不符",
            )
    compare(report["transport"], transport)
    check(
        queue["accelerator"] == expected_node,
        "桌面应用与命令行使用了不同的驱动实例",
    )
    result = {
        "queue": queue,
        "transport": transport,
        "console_before": before,
        "console_after": console_ready(ssh),
        "screen_errors": failures,
    }
    (location / "transport.json").write_text(
        json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf8", newline="\n"
    )
    check(not failures, f"独立应用回读核对成功，屏幕核对失败 {failures}")
    result["presentation"] = trial.result()
    result["tiles"] = trial.tiles
    check(trial.tiles["rgb_sha256"] == report["tiles"]["rgb_sha256"], "两种传输的图层组合结果不同")
    check(
        [(f["frame"], f["rgb_sha256"]) for f in result["presentation"]]
        == [(f["frame"], f["rgb_sha256"]) for f in report["presentation"]],
        "两次实际显示不同",
    )
    print(
        "桌面应用直连通过",
        transport["app_pid"],
        transport["guest_to_host"],
        transport["host_to_guest"],
        flush=True,
    )
    return result


def paired_submissions(ssh, folder, native, mode, reference, pairs):
    check(mode in ("iokit", "accelerator"), "同路径对照要求真实设备窗口")
    runs = []
    times = {"serial": [], "batch": []}
    image_times = {"serial": [], "batch": []}
    for i in range(pairs):
        for kind in ("serial", "batch") if i % 2 == 0 else ("batch", "serial"):
            name = f"pair-{i + 1}-{kind}"
            stats, queue = run_queue(
                ssh, folder / name, native, mode, reference["seed"], serial=kind == "serial"
            )
            compare(reference, stats)
            elapsed = queue["async"]["elapsed_us"]
            times[kind].append(elapsed)
            image_times[kind].append(queue["resident"]["elapsed_us"])
            runs.append({"case": name, "kind": kind, "queue": queue, "transport": stats})
            print(
                name,
                "缓冲区",
                elapsed,
                "us，纹理",
                image_times[kind][-1],
                "us",
                queue["image_batch"],
                flush=True,
            )

    def summarize(samples):
        result = {
            k: {"median_us": statistics.median(v), "min_us": min(v), "max_us": max(v)}
            for k, v in samples.items()
        }
        result["ratio"] = result["serial"]["median_us"] / result["batch"]["median_us"]
        return result

    return {
        "mode": mode,
        "runs": runs,
        "summary": summarize(times),
        "image_summary": summarize(image_times),
    }


def exercise(
    ssh,
    cfg,
    *,
    iokit=False,
    display=None,
    accelerator=False,
    standalone=False,
    batch_pairs=0,
    native_base=False,
):
    check(
        0 <= batch_pairs <= 10 and (not batch_pairs or iokit), "对照组数要求 0 到 10 且启用 IOKit"
    )
    check(not native_base or (accelerator and standalone), "IOGPU 验收要求原版加速器和独立应用对照")
    check(not standalone or display, "直接连接的桌面应用需要显示验收")
    check(not display or iokit, "桌面显示验收要求 IOKit 驱动")
    if display:
        console_ready(ssh)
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
        "accelerator_header": digest(ACCEL_HEADER),
        "metal_header": digest(METAL_HEADER),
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
            modes = ["ram"]
            if iokit:
                modes.append("iokit")
                report["accelerator_preflight"] = check_accelerator(ssh, native)
                if report["accelerator_preflight"]["attached"]:
                    modes.append("accelerator")
            check(not accelerator or "accelerator" in modes, "要求 JKVgpuAccelerator 已附加")
            for mode in modes:
                location = folder / ("window-" + mode)
                seed = report["transport"]["seed"]
                if mode == modes[-1] and display:
                    from vm_screen import WindowCheck, screen

                    report["console_before"] = console_ready(ssh)
                    with screen(*display) as capture:
                        trial = WindowCheck(capture, seed)
                        transport, window = run_queue(ssh, location, native, mode, seed, trial)
                        report["presentation"] = trial.result()
                        report["tiles"] = trial.tiles
                        report["presentation_mode"] = mode
                    report["console_after"] = console_ready(ssh)
                else:
                    transport, window = run_queue(ssh, location, native, mode, seed)
                compare(report["transport"], transport)
                report["windows"][mode] = {"queue": window, "transport": transport}
                print(mode, window, flush=True)
            if standalone:
                report["standalone"] = standalone_app(ssh, sftp, cfg, folder, exe, report, display)
                if report["presentation_mode"] == "accelerator":
                    import vmnet_metal

                    entry = report["windows"]["accelerator"]["queue"]["accelerator"]["entry"]
                    report["old_base"] = test_old_base(ssh, exe, folder, entry)
                    report["declines"] = vmnet_metal.check_declines(
                        ssh, sftp, cfg, exe, report["binaries"], entry
                    )
                    report["port_app"] = standalone_app(
                        ssh, sftp, cfg, folder, exe, report, display, port_only=True
                    )
                    if native_base:
                        from tahoe_port import inspect, sources

                        detail = folder / "device5"
                        detail.mkdir()
                        info = inspect(ssh, sources(folder), detail, metal=True)
                        report["device5"] = info
                        entry = info["result"]["entry"]
                        baseline = report["windows"]["accelerator"]["queue"]["accelerator"]
                        check(
                            info["result"]["parent"] == baseline["parent"]
                            and entry != baseline["entry"],
                            "新旧节点应为不同的桥接子节点",
                        )
                        node = {**baseline, "entry": entry}
                        report["iogpu_app"] = standalone_app(
                            ssh,
                            sftp,
                            cfg,
                            folder,
                            exe,
                            report,
                            display,
                            port_only=True,
                            native_node=node,
                        )
            if batch_pairs:
                report["pairs"] = paired_submissions(
                    ssh, folder, native, modes[-1], report["transport"], batch_pairs
                )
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
    parser.add_argument(
        "--batch-pairs",
        type=int,
        choices=range(11),
        default=0,
        help="追加同一 IOKit 链路的逐条和批量对照组数",
    )
    parser.add_argument("--standalone", action="store_true", help="额外通过独立桌面应用直连 VMnet8")
    parser.add_argument(
        "--native-base", action="store_true", help="对照旧节点，验证 IOGPU 子类创建及绘制"
    )
    parser.add_argument("--accelerator", action="store_true", help="要求第四条加速器路径通过")
    parser.add_argument("--present", action="store_true", help="在 IOKit 路径额外核验桌面实际显示")
    parser.add_argument(
        "--iokit", action="store_true", help="额外要求 IOKit 驱动窗口通过原生 Metal 回调验收"
    )
    options = parser.parse_args()
    if options.native_base:
        options.standalone = options.accelerator = True
    if options.standalone:
        options.present = options.iokit = True
    check(sys.stdin.isatty(), "请在终端中输入测试机本地密码")
    check(not options.present or options.iokit or options.accelerator, "显示验收需要驱动")
    config = preflight(require_media=False)
    login = getpass.getpass("Tahoe local account: ") if options.present else None
    with session(config, options.user, options.host_key, login=login) as client:
        display = (options.user, login) if options.present else None
        exercise(
            client,
            config,
            iokit=options.iokit or options.accelerator or bool(options.batch_pairs),
            display=display,
            accelerator=options.accelerator,
            standalone=options.standalone,
            native_base=options.native_base,
            batch_pairs=options.batch_pairs,
        )
