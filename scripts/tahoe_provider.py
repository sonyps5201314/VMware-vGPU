"""核验固定插件离线、服务预连接、应用逐个接入和后端断开后的行为。"""

import argparse
import hashlib
import json
import plistlib
import re
import shlex
import socket
import struct
import subprocess
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager, nullcontext
from datetime import datetime

from client_test import HOST
from metal_batch import inspect_requests, records
from metal_readback import PROFILE_BYTES, compare, device_profile
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_driver import Guest, write
from tahoe_metal import (
    REV,
    WRAPPERS,
    build,
    cleanup,
    counters,
    run_queue,
    validate_exchange,
)
from tahoe_probe import preflight
from tahoe_ssh import command, guest_info, session
from vmnet_metal import (
    captures,
    check_close,
    compare_session,
    package,
    provider_finished,
    select_peer,
)


def app_identity(sftp, app, binaries, seed):
    contents = app + "/Contents"
    plugin = "PlugIns/JKIOGPU.bundle/Contents"
    files = {
        "MacOS/port-app": "port-app",
        "Info.plist": None,
        plugin + "/Info.plist": "JKIOGPU.bundle/Contents/Info.plist",
        plugin + "/MacOS/JKIOGPU": "JKIOGPU.bundle/Contents/MacOS/JKIOGPU",
    }
    check(
        set(sftp.listdir(contents)) == {"MacOS", "Info.plist", "PlugIns"}
        and set(sftp.listdir(contents + "/" + plugin)) == {"MacOS", "Info.plist"}
        and sftp.listdir(contents + "/PlugIns") == ["JKIOGPU.bundle"],
        "独立应用带有额外配置文件",
    )
    hashes = {}
    for rel, source in files.items():
        with sftp.open(contents + "/" + rel, "rb") as f:
            raw = f.read()
        hashes[rel] = hashlib.sha256(raw).hexdigest()
        if source:
            check(hashes[rel] == binaries[source], "应用或插件文件发生变化")
        else:
            info = plistlib.loads(raw)
            check(
                info["TestSeed"] == seed
                and info["TestIOGPU"]
                and info["TestOffscreen"]
                and not any(k in info for k in ("RegistryID", "HostAddress", "GuestAddress")),
                "测试应用配置异常",
            )
    return hashes


def inventory(ssh, root):
    data = json.loads(command(ssh, [root + "/bundle-check", "--inventory"]))
    check(
        all(isinstance(v, int) and v >= 0 for v in data.values())
        and set(data)
        == {"default_registry_id", "metal_devices", "jk_metal", "iogpu", "ioaccelerators"},
        "无法读取 Metal 系统枚举",
    )
    print("独立进程枚举", data, flush=True)
    return data


def offline(ssh, root, entry, path):
    args = [root + "/port-app", "--expect-offline", root + "/JKIOGPU.bundle"]
    src, out, err = ssh.exec_command(shlex.join(args), timeout=10)
    src.close()
    data = out.read()
    path.write_bytes(err.read())
    status = out.channel.recv_exit_status()
    trial = counters(path, "METAL_OPEN")
    base = counters(path, "METAL_IOGPU")
    check(
        not data
        and status == 0
        and trial["ready"] == 0
        and trial["entry"] == entry
        and base == {"entry": entry, "initialized": 1}
        and counters(path, "METAL_DECLINE")["entry"] == entry,
        f"离线设备返回状态错误，见 {path}",
    )
    check(
        trial["elapsed_us"] < 1500000
        and not any(
            t in path.read_bytes()
            for t in (b"VMNET_READY", b"METAL_ACCELERATOR", b"METAL_PROVIDER", b"METAL_DISCOVER")
        ),
        "离线应用不应等候网络或占用窗口",
    )
    print("离线返回", trial["elapsed_us"], "us", flush=True)
    return {**trial, "log_sha256": digest(path)}


def disconnect(ssh, cfg, root, folder, entry, seed):
    hello = b"RGFX07\n"
    query = struct.pack("<II", 7, 0)
    answer = subprocess.run(
        [HOST, str(seed), "--stdio"],
        input=hello + query + struct.pack("<II", 6, 0),
        capture_output=True,
        timeout=30,
        check=True,
    ).stdout
    check(
        answer[:1] == bytes([seed])
        and answer.endswith(b"RGFXPASS\n")
        and len(answer) == PROFILE_BYTES + 10,
        "离线测试的 GPU 能力页来源无效",
    )
    profile = answer[1:-9]
    info = device_profile(profile)
    results = {}
    for case in ("partial", "ready"):
        argv = [root + "/gpu-provider", cfg["peer"], cfg["host_ip"], "1"]
        src, out, err = ssh.exec_command(shlex.join(argv), timeout=12)
        src.close()
        try:
            first = err.readline().encode()
            endpoint = select_peer(first.strip(), cfg)
            with (
                socket.create_connection(
                    (cfg["peer"], int(endpoint.split(":")[1])),
                    timeout=6,
                    source_address=(cfg["host_ip"], 0),
                ) as conn,
                conn.makefile("rb") as reader,
            ):
                check(reader.read(7) == hello, "图形服务握手异常")
                conn.sendall(struct.pack("<IB", 1, seed))
                check(reader.read(8) == query, "图形服务没有先查询设备")
                conn.sendall(
                    struct.pack("<I", len(profile)) + (profile if case == "ready" else profile[:-1])
                )
                trace = first + err.readline().encode()
                if case == "ready":
                    online = err.readline().encode()
                    check(
                        online.strip()
                        == f"PROVIDER_READY index=1 entry={entry} seed={seed}".encode(),
                        "完整能力页到达后无法接入",
                    )
                    trace += online
                start = time.monotonic()
                conn.shutdown(socket.SHUT_WR)
            trace += err.read()
            rc = out.channel.recv_exit_status()
            elapsed = round(time.monotonic() - start, 5)
            (folder / f"disconnect-{case}.log").write_bytes(trace)
            check(
                rc == 5
                and b"PROVIDER_STOP index=1 " in trace
                and b"PROVIDER_DONE" not in trace
                and (b"PROVIDER_READY" in trace) == (case == "ready")
                and elapsed < 3
                and not out.read(),
                "断开后服务没有及时撤销，或提前发布不完整的设备",
            )
            results[case] = {
                "exit_code": rc,
                "stop_sec": elapsed,
                "log_sha256": hashlib.sha256(trace).hexdigest(),
                "offline": offline(ssh, root, entry, folder / f"offline-{case}.log"),
            }
        finally:
            out.channel.close()
    return {"profile_sha256": info["sha256"], **results}


@contextmanager
def hold_device(ssh, root, path, node):
    src, out, err = ssh.exec_command(
        shlex.join([root + "/port-app", "--inspect-device", root + "/JKIOGPU.bundle"]), timeout=12
    )
    result = {}
    try:
        with path.open("xb") as f:
            for _ in range(24):
                line = err.readline()
                check(line, "只读进程没有取得 GPU 能力")
                f.write(line.encode())
                if line.startswith("METAL_INSPECT "):
                    break
        result["caps"] = counters(path, "METAL_INSPECT")
        result["pid"] = counters(path, "METAL_APP")["pid"]
        result["open_us"] = counters(path, "METAL_OPEN")["elapsed_us"]
        check(
            counters(path, "METAL_DISCOVER")
            == {"entry": node["entry"], "parent": node["parent"], "mapped": 0}
            and counters(path, "METAL_IOGPU") == {"entry": node["entry"], "initialized": 1},
            "查询进程使用了错误的设备或占用了提交窗口",
        )
        names = re.findall(r"^METAL_NAME (.+)$", path.read_text(encoding="utf8"), re.MULTILINE)
        check(len(names) == 1, "只读进程没有唯一的显卡名")
        result["name"] = names[0]
        yield result
        src.write(b"Q\n")
        src.close()
        with path.open("ab") as f:
            f.write(err.read())
        check(
            not out.read()
            and out.channel.recv_exit_status() == 0
            and not any(
                t in path.read_bytes()
                for t in (b"METAL_PROVIDER", b"METAL_ACCELERATOR", b"IOServiceOpen ")
            ),
            "持有的设备在后端离线后仍成功创建了队列，或未释放窗口",
        )
        recheck = counters(path, "METAL_RECHECK")
        check(
            recheck["ready"] == 0 and recheck["elapsed_us"] < 1500000,
            "离线后的队列创建没有及时失败",
        )
        result.update(recheck=recheck, log_sha256=digest(path))
    finally:
        out.channel.close()


def app_run(ssh, sftp, app, index, folder, on_active, *, files=None):
    log = app + f".{index}.log"
    access = files if files is not None else nullcontext()
    with access, sftp.open(log, "wx"):
        pass
    start = time.monotonic()
    argv = ["/usr/bin/open", "-n", "-g", "-W", "--stderr", log, app]
    src, out, err = ssh.exec_command(shlex.join(argv), timeout=100)
    src.close()
    try:
        active = on_active()
        if out.read() or out.channel.recv_exit_status() != 0:
            raise RuntimeError(f"启动应用失败 {err.read(256)!r}")
    finally:
        out.channel.close()
    # Launch Services 可能在应用写完回调和退出日志前返回。
    while True:
        with access, sftp.open(log, "rb") as f:
            lines = f.read(65536)
        if provider_finished(lines):
            break
        if (
            len(lines) >= 65536
            or time.monotonic() - start >= 100
            or any(
                x in lines
                for x in (b"METAL_LIMITS_ERROR ", b"METAL_MISSING ", b"METAL_UNRELEASED ")
            )
        ):
            (folder / "client.log").write_bytes(lines)
            raise RuntimeError(f"独立应用没有写完退出记录，见 {folder}")
        time.sleep(0.075)
    elapsed = round(time.monotonic() - start, 5)
    (folder / "client.log").write_bytes(lines)
    check(
        b"VMNET_READY" not in lines and b"METAL_PROVIDER " in lines,
        f"应用未使用本地服务，见 {folder}",
    )
    return elapsed, active


def report_session(folder, stats, up, reply, node, seed, *, pooled=False):
    log = folder / "client.log"
    check_close(log.read_bytes().splitlines(), reply, True)
    pid = counters(log, "METAL_APP")
    opened = counters(log, "METAL_OPEN")
    provider = counters(log, "METAL_PROVIDER")
    port = counters(log, "METAL_PORT")
    base = counters(log, "METAL_IOGPU")
    discovery = counters(log, "METAL_DISCOVER")
    expected = node["entry"]
    check(pid["detached"] == 1 and pid["pid"] == stats["client"], "应用进程与本地连接不符")
    data = log.read_bytes()
    check(
        discovery == {"entry": expected, "parent": node["parent"], "mapped": 0}
        and data.index(b"METAL_DISCOVER ")
        < data.index(b"METAL_OPEN ")
        < data.index(b"METAL_DEVICE ")
        < data.index(b"METAL_PROVIDER ")
        < data.index(b"METAL_POOLED " if pooled else b"METAL_ACCELERATOR "),
        "创建设备时提前占用了提交窗口",
    )
    check(
        opened["ready"] == 1
        and opened["entry"] == provider["entry"] == port["entry"] == port["api"] == expected
        and base == {"entry": expected, "initialized": 1},
        "加速器或父类状态不符",
    )
    check(len(up) == stats["up"] and len(reply) == stats["down"], "服务与 Windows 收发计数不同")
    check(stats["frames"] == 1 + sum(1 for _ in records(memoryview(up)[7:])), "应答数量不符")
    evidence = {
        "seed": seed,
        "guest_to_host": len(up),
        "host_to_guest": len(reply),
        "guest_to_host_sha256": hashlib.sha256(up).hexdigest(),
        "batch": inspect_requests(up),
        "client_log_sha256": digest(log),
        "host_log_sha256": digest(folder / "host.log"),
    }
    transport, queue = validate_exchange(
        folder, "pooled" if pooled else "accelerator", evidence, reply
    )
    check(
        counters(log, "METAL_REFLECTION")["identifier"] == transport["pipeline_wire_identifier"],
        "插件收到的管线标识与宿主不同",
    )
    expected_port = {"entry": expected, "parent": node["parent"]}
    if not pooled:
        expected_port["type"] = 0x4A4B0001
    check(queue["accelerator"] == expected_port, "应用没有连接指定加速器")
    close = "METAL_EXIT_CLOSE" if b"METAL_EXIT_CLOSE " in log.read_bytes() else "METAL_AUTOCLOSE"
    check(counters(log, close)["commands"] == queue["host"]["submits"], "应用会话收尾命令数不同")
    return {
        "connection": stats,
        "open_us": opened["elapsed_us"],
        "closed_by": close,
        "transport": transport,
        "queue": queue,
    }


def provider_sessions(ssh, sftp, cfg, root, app, folder, node, seed, count):
    argv = [root + "/gpu-provider", cfg["peer"], cfg["host_ip"], str(count)]
    src, out, err = ssh.exec_command(shlex.join(argv), timeout=110)
    src.close()
    rows = []
    proc = None
    inventories = []
    service_log = folder / "provider.log"

    def line():
        data = err.readline()
        if isinstance(data, str):
            data = data.encode()
        with service_log.open("ab") as f:
            f.write(data)
        check(data, "图形服务提前退出")
        return data.strip()

    def fields(prefix):
        raw = line()
        check(raw.startswith(prefix + b" "), f"图形服务状态异常 {raw[:150]}")
        return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", raw.decode())}

    diagnostics = folder / "host.log"
    observers = []
    with (
        ThreadPoolExecutor(max_workers=1) as pool,
        diagnostics.open("xb") as diag,
        ExitStack() as held,
    ):
        try:
            endpoint = select_peer(line(), cfg)
            proc = subprocess.Popen(
                [HOST, str(seed), "--vmnet-provider", str(count), cfg["host_ip"], endpoint],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=diag,
            )
            capture = pool.submit(proc.communicate, timeout=240)
            started = fields(b"PROVIDER_START")
            check(
                started["sessions"] == count and started["entry"] == node["entry"],
                "图形服务绑定的节点错误",
            )
            for index in range(1, count + 1):
                ready = fields(b"PROVIDER_READY")
                check(
                    ready == {"index": index, "entry": node["entry"], "seed": seed},
                    "GPU 服务预连接状态不符",
                )
                inventories.append(inventory(ssh, root))
                path = folder / f"app-{index}"
                path.mkdir()
                if index == 1:
                    observers.append(
                        held.enter_context(hold_device(ssh, root, folder / "idle.log", node))
                    )

                def active(index=index):
                    info = fields(b"PROVIDER_ACTIVE")
                    check(info["index"] == index, "激活的会话顺序错误")
                    if index == 1:
                        observers.append(
                            held.enter_context(hold_device(ssh, root, folder / "busy.log", node))
                        )
                    return info

                print("服务已就绪，启动应用", index, flush=True)
                elapsed, participant = app_run(ssh, sftp, app, index, path, active)
                done = fields(b"PROVIDER_DONE")
                check(
                    done["index"] == index and participant["client"] == done["client"],
                    "会话顺序或进程发生变化",
                )
                check(
                    (done["queries"], done["active_queries"]) == ((3, 1) if index == 1 else (1, 0)),
                    "设备查询与提交队列没有按预期重叠",
                )
                rows.append({**done, "elapsed_sec": elapsed})
            check(not out.read() and out.channel.recv_exit_status() == 0, "图形服务退出异常")
            raw, _ = capture.result(timeout=15)
            check(proc.returncode == 0, "Windows 图形服务退出异常")
        finally:
            out.channel.close()
            if proc and proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    log = diagnostics.read_bytes().splitlines(keepends=True)
    check(sum(l.startswith(b"VMNET_QUEUE ") for l in log) == 1, "需要一条 VMnet 连接")
    check(
        len({r["client"] for r in rows} | {r["pid"] for r in observers} | {started["pid"]})
        == count + 3,
        "没有启动独立的查询、绘图与服务进程",
    )
    checked = []
    for row, (up, reply) in zip(rows, captures(raw, count), strict=True):
        i = row["index"]
        path = folder / f"app-{i}"
        begin = next(
            n for n, l in enumerate(log) if l.strip() == f"PROVIDER_BEGIN index={i}".encode()
        )
        end = next(
            n for n, l in enumerate(log) if l.startswith(f"PROVIDER_END index={i} ".encode())
        )
        check(
            log[end].strip()
            == f"PROVIDER_END index={i} frames={row['frames']} up={row['up']} down={row['down']}".encode(),
            "Windows 和客体应答数不同",
        )
        (path / "host.log").write_bytes(b"".join(log[begin : end + 1]))
        checked.append(report_session(path, row, up, reply, node, seed))
        compare_session(checked[0]["transport"], checked[-1]["transport"], i)
    profile = checked[0]["transport"]["profile"]
    for reader in observers:
        check(
            reader["name"] == profile["name"]
            and len(reader["caps"]) == 4
            and all(profile["device"][key] == value for key, value in reader["caps"].items()),
            "查询进程看到的 Metal 设备与实际渲染进程不同",
        )
    return {
        "server": started,
        "windows_pid": proc.pid,
        "runs": checked,
        "inventories": inventories,
        "observers": observers,
        "host_log_sha256": digest(diagnostics),
        "service_log_sha256": digest(service_log),
    }


def exercise(ssh, cfg, count, *, parallel=False, parallel_sessions=None):
    folder = CACHE / datetime.now().strftime("tahoe-provider-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    guest = Guest(ssh, None)
    node = guest.registry("JKVgpuMetal")
    report = {
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(
            ["git", "status", "--porcelain"], cwd=ROOT
        ).strip(),
        "guest": guest_info(ssh),
        "boot_session": guest.boot(),
        "window_server": guest.read("/usr/bin/pgrep", "-x", "WindowServer"),
        "node": node,
        "vmx_pids": cfg["vmx_pids"],
        "reims_revision": REV,
        "host_sha256": digest(HOST),
        "sdk": command(ssh, ["/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-version"])
        .decode()
        .strip(),
        "sources": {name: digest(ROOT / "guest-metal" / name) for name in WRAPPERS},
    }
    base = (
        command(ssh, ["/usr/bin/mktemp", "-d", "/private/tmp/vgpu-metal-XXXXXXXX"]).decode().strip()
    )
    check(re.fullmatch(r"/private/tmp/vgpu-metal-[a-zA-Z0-9]{8}", base), "临时目录异常")
    seed = 36
    with ssh.open_sftp() as sftp:
        try:
            exe, binaries, plugin = build(ssh, sftp, base, folder)
            root = exe.rsplit("/", 1)[0]
            report.update(
                binaries=binaries, plugin=plugin, build_log_sha256=digest(folder / "make.log")
            )
            report["before"] = inventory(ssh, root)
            report["offline"] = offline(ssh, root, node["entry"], folder / "offline.log")
            report["disconnect"] = disconnect(ssh, cfg, root, folder, node["entry"], seed)
            print("运行同一版本的逐条绘制对照", flush=True)
            reference, queue = run_queue(ssh, folder / "reference", exe, "process", seed)
            report["reference"] = {"transport": reference, "queue": queue}
            check(
                reference["profile"]["sha256"] == report["disconnect"]["profile_sha256"],
                "独立能力页不一致",
            )
            app = package(
                ssh,
                sftp,
                root,
                binaries,
                native_base=True,
                provider=True,
                offscreen=True,
                seed=seed,
            )
            report["app_files"] = app_identity(sftp, app, binaries, seed)
            backend = provider_sessions(ssh, sftp, cfg, root, app, folder, node, seed, count)
            report["provider"] = backend
            compare(reference, backend["runs"][0]["transport"])
            check(
                app_identity(sftp, app, binaries, seed) == report["app_files"],
                "多次启动的应用内容不一致",
            )
            if parallel:
                from tahoe_multiplex import verify_parallel

                report["parallel"] = verify_parallel(
                    ssh,
                    sftp,
                    cfg,
                    exe,
                    binaries,
                    folder / "parallel",
                    node,
                    reference,
                    parallel_sessions or count,
                )
            report["after"] = inventory(ssh, root)
            report["closed"] = offline(ssh, root, node["entry"], folder / "closed.log")
            check(
                report["before"] == report["after"]
                and all(r == report["before"] for r in backend["inventories"]),
                "应用私有测试期间系统设备枚举改变",
            )
            check(
                guest.boot() == report["boot_session"]
                and guest.registry("JKVgpuMetal") == node
                and guest.read("/usr/bin/pgrep", "-x", "WindowServer") == report["window_server"],
                "启动会话或加速器发生变化",
            )
        finally:
            cleanup(sftp, base)
    check(
        preflight(require_media=False) == cfg and digest(HOST) == report["host_sha256"],
        "测试机、网络或宿主程序发生变化",
    )
    write(folder / "passed.json", report)
    print("已验证同一连接上的独立应用和并行设备查询", folder, flush=True)
    return folder


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument(
        "--parallel", action="store_true", help="追加并行绘制以及每个种子的逐条对照"
    )
    parser.add_argument(
        "--sessions",
        type=int,
        choices=range(2, 5),
        default=2,
        help="连续绘制的独立应用数",
    )
    parser.add_argument(
        "--parallel-sessions",
        type=int,
        choices=range(2, 5),
        help="独立指定并行应用数量",
    )
    options = parser.parse_args()
    config = preflight(require_media=False)
    with session(config, options.user, options.host_key) as client:
        exercise(
            client,
            config,
            options.sessions,
            parallel=options.parallel or bool(options.parallel_sessions),
            parallel_sessions=options.parallel_sessions,
        )
