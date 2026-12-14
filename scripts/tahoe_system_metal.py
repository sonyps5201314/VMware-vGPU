"""限时发布 JKIOGPU，用只链接系统框架的客户端测 Metal。"""

import argparse
import getpass
import hashlib
import json
import plistlib
import re
import stat
import struct
import subprocess
import time
from contextlib import contextmanager
from datetime import datetime

from client_test import HOST
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import (
    aqua,
    backend,
    build_probes,
    display_link,
    exposed,
    publication,
    wait_node,
)
from tahoe_drawable import playback, verify_pixels
from tahoe_driver import Guest, driver_config, exclusive, staging, write
from tahoe_metal import (
    CATALOG_HEADER,
    REV,
    UPSTREAM,
    console_ready,
    counters,
    make_guest,
)
from tahoe_multiplex import fields, owners
from tahoe_probe import preflight
from tahoe_ssh import guest_info, session
from vm_screen import screen

PARENT = "/Library/GPUBundles"
BUNDLE = PARENT + "/JKIOGPU.bundle"
EXE = "Contents/MacOS/JKIOGPU"
PLIST = "Contents/Info.plist"
SEAL = "Contents/_CodeSignature/CodeResources"
BASELINE = ROOT / "evidence/2026-12-14/display-link/catalog.json"


def existing_build(source):
    stopped = source / "stopped.json"
    if stopped.is_file():
        state = json.loads(stopped.read_bytes())
        check(
            state["clean_checkout"]
            and state.get("build", {}).get("reims") == REV
            and state["removed"]
            and state["withdrawn"]
            and not state["clients"]
            and not state["nodes"]
            and state["closed"]["released"] == state["closed"]["guards"] == 1
            and state["active"]["default"]["id"] == state["route"]["accelerator"]
            and state["host_binary_sha256"] == digest(HOST),
            "服务构建与当前宿主不匹配或退出验收不完整",
        )
        return state
    baseline = json.loads(BASELINE.read_bytes())
    check(baseline["clean_checkout"] and baseline["display"]["withdrawn"], "主屏验收尚未完成")
    check(baseline["host_sha256"] == digest(HOST), "宿主程序与主屏基线不同")
    return baseline


def physical_profile():
    request = b"RGFX07\n" + struct.pack("<4I", 7, 0, 6, 0)
    result = subprocess.run(
        [HOST, "36", "--stdio"], input=request, capture_output=True, timeout=20, check=True
    )
    wire = result.stdout
    check(
        len(wire) == 11698 and wire[:5] == b"\x24RGFX" and wire[-9:] == b"RGFXPASS\n",
        "实体 GPU 的能力回复无效",
    )
    return wire[1:-9]


def prepare(g, s, base, source, state, *, service=False, folder=None, early_discovery=False):
    if source is None:
        out = make_guest(g.ssh, s, base, folder, service=True)
        state["build"] = {
            "reims": REV,
            "log_sha256": digest(folder / "make.log"),
            "archive_sha256": digest(folder / "sources.tar"),
        }
    else:
        baseline = existing_build(source)
        state["baseline"] = baseline["revision"]
    state["binaries"] = {}
    for d in ("JKIOGPU.bundle", "JKIOGPU.bundle/Contents", "JKIOGPU.bundle/Contents/MacOS"):
        s.mkdir(base + "/" + d, 0o700)
    for name in ("gpu-provider", "JKIOGPU.bundle/" + PLIST, "JKIOGPU.bundle/" + EXE):
        if source is None:
            path = folder / name
            path.parent.mkdir(parents=True, exist_ok=True)
            s.get(out + name, str(path))
            h = digest(path)
            g.read("/bin/cp", out + name, base + "/" + name)
        else:
            h = baseline["binaries"][name]
            check(digest(source / name) == h, "请提供主屏验收通过的同版构建")
            s.put(str(source / name), base + "/" + name)
        check(
            g.read("/usr/bin/shasum", "-a", "256", base + "/" + name).split()[0] == h,
            "构建传输摘要不同",
        )
        if not name.endswith(".plist"):
            s.chmod(base + "/" + name, 0o700)
        state["binaries"][name] = h
    state["sources"] = {}
    sources = [ROOT / "guest-metal/CatalogControl.c", CATALOG_HEADER]
    if not service:
        sources.extend(
            [
                ROOT / "guest-metal/SystemClient.m",
                ROOT / "guest-metal/SystemLayer.mm",
                ROOT / "guest-metal/Queue.mm",
                ROOT / "guest-metal/Workload.h",
            ]
        )
    for p in sources:
        s.put(str(p), base + "/" + p.name)
        state["sources"][p.name] = digest(p)
        check(
            g.read("/usr/bin/shasum", "-a", "256", base + "/" + p.name).split()[0] == digest(p),
            "客户端或控制源码传输失败",
        )
    compile_args = ["/usr/bin/xcrun", "clang", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror"]
    g.read(
        *compile_args,
        "-DJK_SYSTEM_SERVICE=1" if service else "-DJK_SYSTEM_TRIAL=1",
        base + "/CatalogControl.c",
        "-framework",
        "IOKit",
        "-o",
        base + "/catalog-control",
    )
    bundle = base + "/JKIOGPU.bundle"
    if early_discovery:
        check(
            service
            and source is not None
            and b"JKBootProfile" in (source / "JKIOGPU.bundle" / EXE).read_bytes(),
            "需要支持启动前设备发现的已验证插件",
        )
        uid = int(g.read("/usr/bin/id", "-u"))
        check(0 < uid < 2**32, "启动用户无效")
        caps = physical_profile()
        meta = plistlib.loads((source / "JKIOGPU.bundle" / PLIST).read_bytes())
        check(
            meta["CFBundleIdentifier"] == "local.jk.JKIOGPU"
            and not {"JKBootOwner", "JKBootProfile"} & meta.keys(),
            "启动插件配置不符",
        )
        meta.update(JKBootOwner=uid, JKBootProfile=caps)
        payload = plistlib.dumps(meta)
        with s.open(bundle + "/" + PLIST, "wb") as f:
            f.write(payload)
        digest_plist = hashlib.sha256(payload).hexdigest()
        check(
            g.read("/usr/bin/shasum", "-a", "256", bundle + "/" + PLIST).split()[0] == digest_plist,
            "启动前 GPU 能力页传输失败",
        )
        state["boot_profile"] = {
            "uid": uid,
            "sha256": hashlib.sha256(caps).hexdigest(),
            "bytes": len(caps),
            "host": digest(HOST),
            "plist": digest_plist,
        }
    g.read("/usr/bin/codesign", "--sign", "-", bundle)
    g.read("/usr/bin/codesign", "--verify", "--strict", bundle)
    state["signed"] = {
        name: g.read("/usr/bin/shasum", "-a", "256", bundle + "/" + name).split()[0]
        for name in (PLIST, EXE, SEAL)
    }
    if service:
        return None
    client = base + "/system-client"
    g.read(
        *compile_args,
        "-fobjc-arc",
        base + "/SystemClient.m",
        "-framework",
        "Foundation",
        "-framework",
        "Metal",
        "-o",
        client,
    )
    symbols = g.read("/usr/bin/xcrun", "nm", "-u", client)
    check(
        "_MTLCopyAllDevices" in symbols
        and "_MTLCreateSystemDefaultDevice" in symbols
        and not any(
            t in symbols
            for t in (
                "_IOService",
                "_IORegistry",
                "_dlopen",
                "_dlsym",
                "_socket",
                "Rgfx",
                "JKIOGPU",
            )
        ),
        "系统客户端依赖了项目入口",
    )
    state["dependencies"] = g.read("/usr/bin/xcrun", "otool", "-L", client).splitlines()[1:]
    state["client_sha256"] = g.read("/usr/bin/shasum", "-a", "256", client).split()[0]
    return client


def layer_app(g, s, base, state):
    data = subprocess.check_output(
        ["git", "show", REV + ":crates/reims-vgpu-vulkan/metallibs/depth_denormals.metallib"],
        cwd=UPSTREAM,
    )
    state["metallib_sha256"] = hashlib.sha256(data).hexdigest()
    app = base + "/SystemLayer.app"
    for directory in (base + "/build", app, app + "/Contents", app + "/Contents/MacOS"):
        s.mkdir(directory, 0o700)
    with s.open(base + "/build/Paint.inc", "wx") as f:
        f.write(",".join(str(x) for x in data).encode())
    info = {
        "CFBundleExecutable": "SystemLayer",
        "CFBundleIdentifier": "local.jk.SystemLayer",
        "CFBundleName": "SystemLayer",
        "CFBundleVersion": "1",
        "CFBundlePackageType": "APPL",
        "LSUIElement": True,
        "TestPixelWidth": 1920,
        "TestPixelHeight": 1080,
        "TestFramebufferOnly": True,
    }
    with s.open(app + "/Contents/Info.plist", "wx") as f:
        f.write(plistlib.dumps(info))
    exe = app + "/Contents/MacOS/SystemLayer"
    frameworks = [
        x
        for name in ("AppKit", "Foundation", "Metal", "QuartzCore", "CoreGraphics", "IOSurface")
        for x in ("-framework", name)
    ]
    g.read(
        "/usr/bin/xcrun",
        "clang++",
        "-std=c++17",
        "-arch",
        "x86_64",
        "-Os",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-deprecated-declarations",
        "-Wno-unused-parameter",
        "-fobjc-arc",
        "-Wl,-dead_strip",
        base + "/Queue.mm",
        base + "/SystemLayer.mm",
        *frameworks,
        "-o",
        exe,
    )
    symbols = g.read("/usr/bin/xcrun", "nm", "-u", exe)
    check(
        "_MTLCreateSystemDefaultDevice" in symbols
        and "_CGDirectDisplayCopyCurrentMetalDevice" in symbols
        and not any(
            t in symbols
            for t in (
                "_IOService",
                "_IORegistry",
                "_dlopen",
                "_dlsym",
                "_socket",
                "Rgfx",
                "JKIOGPU",
            )
        ),
        "图层应用含项目设备加载或传输入口",
    )
    state["layer_dependencies"] = g.read("/usr/bin/xcrun", "otool", "-L", exe).splitlines()[1:]
    state["layer_sha256"] = g.read("/usr/bin/shasum", "-a", "256", exe).split()[0]
    return app


def build_upstream(g, s, base, state):
    source = "guest/bundle/tools/submit_probe.m"
    data = subprocess.check_output(["git", "show", REV + ":" + source], cwd=UPSTREAM)
    name = base + "/submit_probe.m"
    exe = base + "/submit_probe"
    with s.open(name, "wx") as f:
        f.write(data)
    h = hashlib.sha256(data).hexdigest()
    check(g.read("/usr/bin/shasum", "-a", "256", name).split()[0] == h, "上游源码传输不一致")
    g.read(
        "/usr/bin/xcrun",
        "clang",
        "-arch",
        "x86_64",
        "-O2",
        "-fobjc-arc",
        name,
        "-framework",
        "Foundation",
        "-framework",
        "Metal",
        "-o",
        exe,
    )
    state["upstream"] = {
        "path": source,
        "revision": REV,
        "source_sha256": h,
        "binary_sha256": g.read("/usr/bin/shasum", "-a", "256", exe).split()[0],
    }
    return exe


def route_diagnostic(g, s, base, state):
    path = ROOT / "guest-metal/DisplayRoute.m"
    src = base + "/DisplayRoute.m"
    exe = base + "/display-route"
    s.put(str(path), src)
    state["sources"][path.name] = digest(path)
    check(
        g.read("/usr/bin/shasum", "-a", "256", src).split()[0] == digest(path), "显示诊断源码不一致"
    )
    g.read(
        "/usr/bin/xcrun",
        "clang",
        "-arch",
        "x86_64",
        "-fobjc-arc",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-deprecated-declarations",
        src,
        "-framework",
        "CoreGraphics",
        "-framework",
        "IOKit",
        "-framework",
        "Metal",
        "-framework",
        "Foundation",
        "-o",
        exe,
    )
    state["route_binary_sha256"] = g.read("/usr/bin/shasum", "-a", "256", exe).split()[0]

    def sample():
        rc, out, err = g.execute([exe], allow_failure=True, timeout=6)
        if rc:
            return {"exit": rc, "error": err[:300]}
        return json.loads(out)

    return sample


def check_session(folder, log, entry, token, count, draws, upload, readback, *, upstream=False):
    text = log.read_bytes()
    service = counters(log, "METAL_SERVICE")

    def one(path, prefix, match):
        rows = [
            line
            for line in (folder / path).read_bytes().splitlines()
            if line.startswith(prefix + match)
        ]
        check(len(rows) == 1, "找不到唯一的服务或宿主回执")
        return fields(rows[0][len(prefix) :], match.rstrip())

    stats = one("host.log", f"MUX_TRACE slot={token} ".encode(), b"RGFX07 ")
    done = one("provider.log", b"", f"MUX_DONE slot={token} ".encode())
    active = one("provider.log", b"", f"MUX_ACTIVE slot={token} ".encode())
    pid = (
        active["client"]
        if upstream
        else counters(log, "METAL_APP" if draws else "SYSTEM_CLIENT")["pid"]
    )
    check(
        done["client"] == active["client"] == pid
        and counters(log, "METAL_POOLED")["entry"] == entry
        and stats["submits"] == service["commands"] == count
        and stats["draws"] == draws
        and stats["upload"] == service["upload"] == upload
        and stats["readback"] == service["readback"] == readback
        and service["created"] == service["released"] == (9 if upstream else 15 if draws else 10)
        and stats["gpu_ns"] == service["gpu_ns"] > 0
        and b"METAL_MISSING " not in text
        and b"METAL_UNRELEASED " not in text
        and text.count(f"CLOSE commands={count}\n".encode()) == 1,
        "系统客户端、服务进程和 GPU 记录不同",
    )
    return {"pid": pid, "host": stats, "completion": done, "service": service}


PLUGIN_DIRS = ("", "/Contents", "/Contents/MacOS", "/Contents/_CodeSignature")


def remove_files(g, s, dirs, files, state):
    wait_node(g, None)
    for path, h in files.items():
        info = s.lstat(path)
        check(
            stat.S_ISREG(info.st_mode)
            and info.st_uid == 0
            and g.read("/usr/bin/shasum", "-a", "256", path).split()[0] == h,
            "插件已变化，保留现场",
        )
    for path in files:
        g.read("/bin/unlink", path, admin=True)
    for path in reversed(dirs):
        g.read("/bin/rmdir", path, admin=True)
    state["removed"] = "JKIOGPU.bundle" not in s.listdir(PARENT)
    check(state["removed"], "临时插件未撤销")


def boot_files(g, s, signed, *, remove=False):
    check(set(signed) == {EXE, PLIST, SEAL}, "插件清单异常")
    dirs = [BUNDLE + name for name in PLUGIN_DIRS]
    for directory in [PARENT, *dirs]:
        info = s.lstat(directory)
        check(
            stat.S_ISDIR(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o022,
            "插件目录类型、权限或所有者变化",
        )
    files = {BUNDLE + "/" + name: value for name, value in signed.items()}
    for path, h in files.items():
        info = s.lstat(path)
        check(
            stat.S_ISREG(info.st_mode)
            and info.st_uid == 0
            and not info.st_mode & 0o022
            and g.read("/usr/bin/shasum", "-a", "256", path).split()[0] == h,
            "启动插件与预装记录不符",
        )
    g.read("/usr/bin/codesign", "--verify", "--strict", BUNDLE)
    if remove:
        remove_files(g, s, dirs, files, {})


@contextmanager
def installed(g, s, base, state, *, before_remove=None, hold=False):
    parent = s.lstat(PARENT)
    check(
        stat.S_ISDIR(parent.st_mode)
        and parent.st_uid == 0
        and not parent.st_mode & 0o022
        and "JKIOGPU.bundle" not in s.listdir(PARENT),
        "系统插件目录状态不符",
    )
    kept = False
    dirs, files = [], {}
    try:
        for name in PLUGIN_DIRS:
            path = BUNDLE + name
            g.read("/bin/mkdir", "-m", "755", path, admin=True)
            dirs.append(path)
        for name, h in state["signed"].items():
            path = BUNDLE + "/" + name
            g.read(
                "/usr/bin/install",
                "-o",
                "root",
                "-g",
                "wheel",
                "-m",
                "755" if name == EXE else "644",
                base + "/JKIOGPU.bundle/" + name,
                path,
                admin=True,
            )
            files[path] = h
            check(g.read("/usr/bin/shasum", "-a", "256", path).split()[0] == h, "安装内容不一致")
        g.read("/usr/bin/codesign", "--verify", "--strict", BUNDLE)
        yield
        kept = hold
    finally:
        if before_remove:
            before_remove()
        if not kept:
            remove_files(g, s, dirs, files, state)


def client_run(g, client, folder, key):
    rc, out, err = g.execute([client], allow_failure=True, timeout=12)
    path = folder / (key + ".txt")
    path.write_text(out + err, encoding="utf8", newline="\n")
    print(key, rc, out[:280], err[-320:], flush=True)
    return {"exit": rc, "log_sha256": digest(path)}


def run(g, s, cfg, folder, source, *, linked=False):
    n, b, _, target, _ = driver_config("catalog")
    driver = g.observe(s, n, b, target)
    check(
        driver["loaded"] == driver["aux"] == target["uuid"]
        and driver["package"] == target
        and not exposed(g)
        and not owners(g.ssh),
        "目录驱动或服务尚未就绪",
    )
    node = g.registry("JKVgpuMetal")
    ws = ["/usr/bin/pgrep", "-x", "WindowServer"]
    state = {
        "driver": driver,
        "host_binary_sha256": digest(HOST),
        "guest": guest_info(g.ssh),
        "boot": g.boot(),
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT),
        "before": console_ready(g.ssh),
        "ws_before": g.read(*ws),
        "backend": node,
        "vmx": cfg["vmx_pids"],
        "linked": linked,
    }
    try:
        with staging(g.ssh, s) as base:
            client = prepare(g, s, base, source, state, folder=folder)
            app = layer_app(g, s, base, state)
            if linked:
                tools = base + "/discovery"
                s.mkdir(tools, 0o700)
                state["probes"] = build_probes(g, s, tools, folder)
                state["initial"] = aqua(g, s, tools, "initial")
                probe = build_upstream(g, s, base, state)
                sample = route_diagnostic(g, s, base, state)
                state["routing"] = {"before": sample()}
            layer = folder / "layer"
            layer.mkdir()
            state["control"] = client_run(g, client, folder, "control")
            check(
                state["control"]["exit"] == 2
                and counters(folder / "control.txt", "SYSTEM_COUNT") == {"devices": 0},
                "已存在其他系统设备或枚举程序异常",
            )
            with (
                screen(g.ssh.get_transport().get_username(), g.login) as capture,
                installed(g, s, base, state),
                backend(g, cfg, base, node, folder, state),
            ):
                write(folder / "progress.json", state)
                start = time.monotonic()
                with publication(g, base, "trial-display" if linked else "trial", state) as entry:
                    state["active"] = client_run(g, client, folder, "active")
                    if state["active"]["exit"] == 0:
                        if linked:
                            state["aqua"] = aqua(g, s, tools, "during")
                            state["routing"]["active"] = sample()
                            write(folder / "progress.json", state)
                        state["screen"] = playback(g, s, app, layer, capture, 87, (1920, 1080))
                        if linked:
                            rc, out, err = g.execute(
                                [probe, "-t", "0.15", "rate.wait.tiny"],
                                timeout=5,
                                allow_failure=True,
                            )
                            (folder / "upstream.txt").write_text(
                                out + err, encoding="utf8", newline="\n"
                            )
                            state["upstream"]["exit"] = rc
                            state["routing"]["after_work"] = sample()
                state["lease_seconds"] = round(time.monotonic() - start, 4)
            state["after_control"] = client_run(g, client, folder, "after")
            if linked:
                state["final"] = aqua(g, s, tools, "final")
                state["routing"]["after"] = sample()
    finally:
        write(folder / "progress.json", state)
        time.sleep(2)
        state.update(
            ws_after=g.execute(ws, allow_failure=True)[1].strip(),
            clients=owners(g.ssh),
            nodes=exposed(g),
            boot_after=g.boot(),
        )
        write(folder / "observed.json", state)
    path = folder / "active.txt"
    check(
        state["removed"]
        and state["withdrawn"]
        and not state["clients"]
        and not state["nodes"]
        and state["after_control"]["exit"] == 2
        and state["boot"] == state["boot_after"],
        "临时发布未恢复",
    )
    check(
        state["active"]["exit"] == 0
        and counters(path, "SYSTEM_COUNT") == {"devices": 1}
        and counters(path, "SYSTEM_DEFAULT") == {"id": entry}
        and counters(path, "SYSTEM_DEVICE")["id"] == entry
        and counters(path, "SYSTEM_COPY") == {"bytes": 49152, "commands": 3},
        "系统设备枚举、默认设备或标准复制操作未通过",
    )
    state["copy"] = check_session(folder, path, entry, 1, 3, 0, 49152, 49152)
    log = folder / "layer/client.log"
    state["primary"] = counters(log, "SYSTEM_SCREEN")
    state["pixels"] = verify_pixels(log, 87, True, (1920, 1080), frames=3)
    state["drawing"] = check_session(folder, log, entry, 5, 3, 12, 3120, 24883200)
    check(
        state["primary"]["primary"] == entry
        and state["stop"]["sessions"] == (3 if linked else 2)
        and not state["screen"]["failures"]
        and [x["frame"] for x in state["screen"]["frames"]] == [0, 1, 2]
        and state["copy"]["pid"] != state["drawing"]["pid"]
        and digest(HOST) == state["host_binary_sha256"],
        "默认设备、图层显示或回收不符",
    )
    write(folder / "client-verified.json", state)
    check(state["ws_after"] == state["ws_before"], "WindowServer 会话发生变化")
    state["after"] = console_ready(g.ssh)
    if linked:
        state["route"] = display_link(state["aqua"], entry)
        check(
            state["final"]["framebuffers"] == state["initial"]["framebuffers"]
            and state["initial"]["displays"] == state["final"]["displays"],
            "主屏状态未恢复",
        )
        log = folder / "upstream.txt"
        match = re.search(
            rb"^submit_probe: rate\.wait\.tiny OK n=(\d+) ", log.read_bytes(), re.MULTILINE
        )
        check(
            state["upstream"]["exit"] == 0 and match and int(match[1]) > 0, "上游原版提交程序未通过"
        )
        # 上游先执行 32 次同步预热，再按时限循环，每条命令填充 16 字节。
        total = int(match[1]) + 32
        state["upstream"]["session"] = check_session(
            folder, log, entry, 9, total, 0, 0, 16 * total, upstream=True
        )
        write(folder / "linked-clients.json", state)
        main = next(d for d in state["aqua"]["displays"] if d["main"])
        check(
            state["primary"]["associated"] == main["gpu"].get("id") == entry
            and state["primary"]["display"] == main["id"],
            "主屏 Metal 查询未返回同一设备",
        )
    write(folder / "passed.json", state)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument("--build", help="复用 artifacts 下已验证的主屏构建，默认从源码构建")
    parser.add_argument(
        "--link-display", action="store_true", help="同时关联主屏并运行上游原版提交程序"
    )
    parser.add_argument(
        "--temporary-system-trial",
        action="store_true",
        required=True,
        help="会临时安装系统插件并发布最多 8 秒，可能导致图形会话重启",
    )
    args = parser.parse_args()
    source = (CACHE / args.build).resolve() if args.build else None
    if source is not None:
        check(source.parent == CACHE.resolve() and source.is_dir(), "构建目录无效")
    cfg = preflight(require_media=False)
    folder = CACHE / datetime.now().strftime("system-metal-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    login = getpass.getpass("Tahoe local account: ")
    with (
        exclusive(),
        session(cfg, args.user, args.host_key, login=login) as ssh,
        ssh.open_sftp() as s,
    ):
        run(Guest(ssh, login), s, cfg, folder, source, linked=args.link_display)
