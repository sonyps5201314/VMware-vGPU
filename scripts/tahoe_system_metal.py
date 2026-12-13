"""限时发布经同版主屏回归的 JKIOGPU，用只链接系统框架的客户端测 Metal。"""

import argparse
import getpass
import json
import stat
import subprocess
import time
from contextlib import contextmanager
from datetime import datetime

from client_test import HOST
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import backend, exposed, publication, wait_node
from tahoe_driver import Guest, driver_config, exclusive, staging, write
from tahoe_metal import CATALOG_HEADER, console_ready, counters
from tahoe_multiplex import owners
from tahoe_probe import preflight
from tahoe_ssh import guest_info, session

PARENT = "/Library/GPUBundles"
BUNDLE = PARENT + "/JKIOGPU.bundle"
EXE = "Contents/MacOS/JKIOGPU"
PLIST = "Contents/Info.plist"
SEAL = "Contents/_CodeSignature/CodeResources"
BASELINE = ROOT / "evidence/2026-12-14/display-link/catalog.json"


def prepare(g, s, base, source, state):
    baseline = json.loads(BASELINE.read_bytes())
    check(baseline["clean_checkout"] and baseline["display"]["withdrawn"], "主屏验收尚未完成")
    check(baseline["host_sha256"] == digest(HOST), "宿主程序与主屏基线不同")
    state["baseline"] = baseline["revision"]
    state["binaries"] = {}
    for d in ("JKIOGPU.bundle", "JKIOGPU.bundle/Contents", "JKIOGPU.bundle/Contents/MacOS"):
        s.mkdir(base + "/" + d, 0o700)
    for name in ("gpu-provider", "JKIOGPU.bundle/" + PLIST, "JKIOGPU.bundle/" + EXE):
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
    for p in (
        ROOT / "guest-metal/SystemClient.m",
        ROOT / "guest-metal/CatalogControl.c",
        CATALOG_HEADER,
    ):
        s.put(str(p), base + "/" + p.name)
        state["sources"][p.name] = digest(p)
        check(
            g.read("/usr/bin/shasum", "-a", "256", base + "/" + p.name).split()[0] == digest(p),
            "客户端或控制源码传输失败",
        )
    compile_args = ["/usr/bin/xcrun", "clang", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror"]
    g.read(
        *compile_args,
        "-DJK_SYSTEM_TRIAL=1",
        base + "/CatalogControl.c",
        "-framework",
        "IOKit",
        "-o",
        base + "/catalog-control",
    )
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
    bundle = base + "/JKIOGPU.bundle"
    g.read("/usr/bin/codesign", "--sign", "-", bundle)
    g.read("/usr/bin/codesign", "--verify", "--strict", bundle)
    state["signed"] = {
        name: g.read("/usr/bin/shasum", "-a", "256", bundle + "/" + name).split()[0]
        for name in (PLIST, EXE, SEAL)
    }
    return client


@contextmanager
def installed(g, s, base, state):
    parent = s.lstat(PARENT)
    check(
        stat.S_ISDIR(parent.st_mode)
        and parent.st_uid == 0
        and not parent.st_mode & 0o022
        and "JKIOGPU.bundle" not in s.listdir(PARENT),
        "系统插件目录状态不符",
    )
    dirs, files = [], {}
    try:
        for name in ("", "/Contents", "/Contents/MacOS", "/Contents/_CodeSignature"):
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
    finally:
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


def client_run(g, client, folder, key):
    rc, out, err = g.execute([client], allow_failure=True, timeout=12)
    path = folder / (key + ".txt")
    path.write_text(out + err, encoding="utf8", newline="\n")
    print(key, rc, out[:280], err[-320:], flush=True)
    return {"exit": rc, "log_sha256": digest(path)}


def run(g, s, cfg, folder, source):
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
        "host_sha256": digest(HOST),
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
    }
    try:
        with staging(g.ssh, s) as base:
            client = prepare(g, s, base, source, state)
            state["control"] = client_run(g, client, folder, "control")
            check(
                state["control"]["exit"] == 2
                and counters(folder / "control.txt", "SYSTEM_COUNT") == {"devices": 0},
                "已存在其他系统设备或枚举程序异常",
            )
            with installed(g, s, base, state), backend(g, cfg, base, node, folder, state):
                write(folder / "progress.json", state)
                start = time.monotonic()
                with publication(g, base, "trial", state) as entry:
                    state["active"] = client_run(g, client, folder, "active")
                state["lease_seconds"] = round(time.monotonic() - start, 4)
            state["after_control"] = client_run(g, client, folder, "after")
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
    complete = counters(path, "METAL_SERVICE")
    peer = counters(folder / "provider.log", "MUX_DONE")
    check(
        complete["commands"] == 3
        and complete["created"] == complete["released"]
        and complete["readback"] == complete["upload"] == 49152
        and complete["gpu_ns"] > 0
        and peer["client"] == counters(path, "SYSTEM_CLIENT")["pid"]
        and state["stop"]["sessions"] == 1,
        "用户进程与服务回执不一致",
    )
    write(folder / "client-verified.json", state)
    check(state["ws_after"] == state["ws_before"], "WindowServer 会话发生变化")
    state["after"] = console_ready(g.ssh)
    write(folder / "passed.json", state)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument("--build", required=True, help="artifacts 下已验证的主屏构建目录名")
    parser.add_argument(
        "--temporary-system-trial",
        action="store_true",
        required=True,
        help="会临时安装系统插件并发布最多 8 秒，可能导致图形会话重启",
    )
    args = parser.parse_args()
    source = (CACHE / args.build).resolve()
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
        run(Guest(ssh, login), s, cfg, folder, source)
