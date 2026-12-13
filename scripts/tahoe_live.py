"""在同一个图形服务中验收分段复用、满载拒绝、空闲保活和停止接入后的排空。"""

import argparse
import hashlib
import json
import re
import shlex
import subprocess
import time
from contextlib import contextmanager
from datetime import datetime

from client_test import HOST
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_driver import Guest, write
from tahoe_metal import REV, WRAPPERS, build, cleanup, counters, validate
from tahoe_multiplex import fields, owners
from tahoe_probe import preflight
from tahoe_provider import app_identity, app_run, hold_device, inventory, offline
from tahoe_ssh import command, guest_info, session
from vmnet_metal import package, select_peer

BASELINE = ROOT / "evidence/2026-12-13/multiplex/multiplex.json"


@contextmanager
def held(ssh, app, path, seed):
    src, out, err = ssh.exec_command(shlex.quote(app + "/Contents/MacOS/port-app"), timeout=60)
    log = path / "client.log"
    try:
        with log.open("xb") as f:
            for _ in range(40):
                data = err.readline()
                check(data, "等待中的应用提前退出")
                f.write(data.encode())
                if data.startswith("METAL_HELD "):
                    break
        check(
            counters(log, "METAL_HELD") == {"completed": 64, "seed": seed}, "没有在指定命令处暂停"
        )
        yield
        src.write(b"R\n")
        src.close()
        with log.open("ab") as f:
            f.write(err.read())
        check(
            not out.read()
            and out.channel.recv_exit_status() == 0
            and counters(log, "METAL_RESUME") == {"seed": seed},
            "原进程未继续工作",
        )
    finally:
        out.channel.close()


def verify_copies(directory, client, row):
    seed = row["seed"]
    expected = hashlib.sha256()
    for i in range(2816):
        line = bytes(((seed + j * 17 + i * 7) ^ (i >> 8)) & 255 for j in range(256))
        expected.update(line * 48)
    result = expected.hexdigest()
    check(
        re.findall(
            rb"^METAL_LONG commands=2816 copied=34603008 sha256=([0-9a-f]{64})$",
            client.read_bytes(),
            re.MULTILINE,
        )
        == [result.encode()],
        "长队列回读摘要不同",
    )
    host = counters(directory / "host.log", "RGFX07")
    local = counters(client, "METAL_SERVICE")
    check(
        host["submits"] == local["commands"] == 2816
        and host["gpu_ns"] == local["gpu_ns"] > 0
        and local["created"] == local["released"]
        and host["upload"] == host["readback"] == local["upload"] == local["readback"] == 34603008
        and row["up"] > 32 * 1024 * 1024
        and row["down"] > 32 * 1024 * 1024
        and row["frames"] > 8192,
        "没有跨越原有的会话长度和双向字节限制",
    )
    check(
        b"METAL_WORK_DONE\n" in client.read_bytes()
        and re.findall(
            rb"^METAL_(?:EXIT_CLOSE|AUTOCLOSE) commands=(\d+)$", client.read_bytes(), re.MULTILINE
        )
        == [b"2816"],
        "连续复制未完成或没有释放",
    )
    return {"host": host, "local": local, "readback_sha256": result}


def verify_logs(folder, rows, refs, node):
    log = (folder / "host.log").read_bytes().splitlines()
    check(sum(l.startswith(b"VMNET_QUEUE ") for l in log) == 1, "出现多条 TCP 连接")
    threads = {}
    identifiers = []
    for row in rows:
        token = row["slot"]
        seed = row["seed"]
        ref = refs[seed]
        prefix = f"MUX_TRACE slot={token} ".encode()
        current = [s[len(prefix) :] for s in log if s.startswith(prefix)]
        streams = [s for s in log if s.startswith(f"LIVE_STREAM token={token} ".encode())]
        releases = [s for s in log if s.startswith(f"LIVE_RELEASE token={token} ".encode())]
        check(len(streams) == len(releases) == 1, "队列收发或释放记录不唯一")
        sent = fields(streams[0], b"LIVE_STREAM")
        release = fields(releases[0], b"LIVE_RELEASE")
        tid = int(re.search(rb"thread=ThreadId\((\d+)\)", releases[0])[1])
        index = (token - 1) % 4
        check(threads.setdefault(index, tid) == tid, "复用时工作线程改变")
        check(
            release["seed"] == seed
            and sent["frames"] == release["frames"] == row["frames"]
            and sent["up"] == row["up"]
            and release["down"] == row["down"],
            "客体与宿主帧数或内容长度不同",
        )
        directory = folder / f"queue-{token}"
        client = directory / "client.log"
        logdata = client.read_bytes()
        check(
            counters(client, "METAL_APP")["pid"] == row["client"]
            and counters(client, "METAL_POOLED")
            == {"entry": node["entry"], "parent": node["parent"]}
            and counters(client, "METAL_IOGPU") == {"entry": node["entry"], "initialized": 1}
            and f"METAL_PROFILE sha256={ref['profile']['sha256']}".encode() in logdata,
            "应用身份、加速器或能力页错误",
        )
        row.update(
            thread=tid,
            client_log_sha256=digest(client),
            expanded=sent["expanded"],
            expanded_sha256=re.search(rb"sha256=([a-f0-9]{64})", streams[0])[1].decode(),
        )
        if row["cancelled"]:
            check(
                release["cancelled"] == 1
                and len(current) == 1
                and counters(client, "METAL_ABANDON") == {"completed": 64, "seed": seed}
                and b"METAL_WORK_DONE" not in logdata,
                "没有观察到独立回收",
            )
            continue
        (directory / "host.log").write_bytes(b"\n".join(current) + b"\n")
        if token == 13:
            check(release["cancelled"] == 0 and len(current) == 4, "连续复制意外退出")
            row["long_copies"] = verify_copies(directory, client, row)
            continue
        check(
            release["cancelled"] == 0
            and len(current) == 5
            and row["down"] == ref["host_to_guest"]
            and row["expanded"] == ref["batch"]["expanded_bytes"]
            and row["expanded_sha256"] == ref["batch"]["expanded_sha256"],
            "同种子的完整请求摘要或应答长度不同",
        )
        q = validate(directory, "pooled")
        profile = ref["profile"]
        check(
            q["metal_device"]["device"] == profile["device"] | {"id": node["entry"]}
            and q["metal_device"]["name"] == profile["name"]
            and q["pipeline"] == ref["pipeline"]
            and row["up"] == sent["expanded"] + 8 * q["batch"]["groups"]
            and q["host"]["draws"] == 512
            and q["host"]["submits"] == 1327,
            "工作队列内容或设备不符",
        )
        hashes = re.findall(rb"^METAL_IOSURFACE sha256=([a-f0-9]{64})$", logdata, re.MULTILINE)
        check(
            hashes == [ref["texture_sha256"].encode()] and logdata.count(b"METAL_WORK_DONE\n") == 1,
            "IOSurface 图像或工作结束记录错误",
        )
        close = "METAL_EXIT_CLOSE" if b"METAL_EXIT_CLOSE " in logdata else "METAL_AUTOCLOSE"
        check(counters(client, close)["commands"] == 1327, "释放计数错误")
        identifier = counters(client, "METAL_REFLECTION")["identifier"]
        identifiers.append(identifier)
        row.update(
            queue=q,
            wire_identifier=identifier,
            iosurface_sha256=hashes[0].decode(),
            closed_by=close,
        )
    check(
        len(set(threads.values())) == 2
        and sorted(identifiers) == list(range(1, len(identifiers) + 1)),
        "工作线程或管线标识发生复用",
    )
    return threads


def run_service(ssh, sftp, cfg, root, binaries, folder, node, idle):
    baseline = json.loads(BASELINE.read_bytes())
    refs = {r["transport"]["seed"]: r["transport"] for r in baseline["parallel"]["runs"]}
    check(not owners(ssh), "启动前有其他客户端占用窗口")
    rows = []
    prepared = {}
    # (编号，种子，是否持有队列等待继续，是否提前退出)
    cases = [
        (1, 36, True, False),
        (2, 53, True, False),
        (6, 70, False, True),
        (10, 87, False, False),
        (5, 53, False, False),
        (9, 70, False, False),
        (13, 87, False, False),
        (17, 36, True, False),
    ]
    for token, seed, pause, abandon in cases:
        app = package(
            ssh,
            sftp,
            root,
            binaries,
            native_base=True,
            provider=True,
            offscreen=True,
            seed=seed,
            stop_after_copies=abandon,
            hold_after_copies=pause,
            long_copies=token == 13,
        )
        path = folder / f"queue-{token}"
        path.mkdir()
        prepared[token] = (app, path, seed, abandon, app_identity(sftp, app, binaries, seed))
    argv = [root + "/gpu-provider", cfg["peer"], cfg["host_ip"], "2", "--live"]
    src, out, err = ssh.exec_command(shlex.join(argv), timeout=55)
    proc = None
    trace = folder / "service.log"

    def line():
        text = err.readline().encode()
        with trace.open("ab") as f:
            f.write(text)
        check(text, "图形服务提前退出")
        return text.strip()

    def status(tag):
        return fields(line(), tag)

    @contextmanager
    def queued(token, live):
        app, path, seed, cancelled, identity = prepared[token]

        def activated():
            event = status(b"MUX_ACTIVE")
            check(
                event["slot"] == token
                and event["seed"] == seed
                and event["live"] == live
                and event["offset"] == ((token - 1) % 4) * 98304,
                "队列编号、分段或并发数不符",
            )
            print("接入", event, flush=True)
            return event

        if token in (1, 2, 17):
            with held(ssh, app, path, seed):
                active = activated()
                yield
        else:
            _, active = app_run(ssh, sftp, app, token, path, activated)
            yield
        done = status(b"MUX_CANCEL" if cancelled else b"MUX_DONE")
        check(done["slot"] == token and done["client"] == active["client"], "回收了错误的应用")
        check(app_identity(sftp, app, binaries, seed) == identity, "测试中应用数据发生变化")
        rows.append(active | done | {"cancelled": cancelled})
        print("已回收", token, done["frames"], flush=True)

    with (folder / "host.log").open("xb") as diag:
        try:
            endpoint = select_peer(line(), cfg)
            proc = subprocess.Popen(
                [HOST, "36", "--vmnet-live", "2", cfg["host_ip"], endpoint],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=diag,
            )
            ready = status(b"MUX_READY")
            check(
                ready["entry"] == node["entry"]
                and ready["slots"] == 2
                and ready["type"] == 0x4A4B0001
                and ready["bytes"] == 393216
                and ready["stride"] == 98304,
                "持续服务没有打开正确的驱动窗口",
            )
            clients = owners(ssh)
            check(len(clients) == 1, "服务没有独占映射")
            with queued(1, 1):
                with queued(2, 2):
                    with hold_device(ssh, root, folder / "busy.log", node) as busy:
                        check(owners(ssh) == clients, "满载时驱动窗口发生变化")
                    check(status(b"LIVE_BUSY") == {"active": 2}, "满载未拒绝额外申请")
                for token in (6, 10):
                    with queued(token, 2):
                        pass
            check(owners(ssh) == clients and proc.poll() is None, "全部应用退出后服务或映射已退出")
            print("全部应用退出，检查空闲保活", idle, flush=True)
            begin = time.monotonic()
            deadline = begin + idle
            while time.monotonic() < deadline:
                try:
                    proc.wait(timeout=min(12, max(0, deadline - time.monotonic())))
                except subprocess.TimeoutExpired:
                    check(not out.channel.exit_status_ready(), "客体服务在空闲期间退出")
                else:
                    raise RuntimeError("Windows 后端在空闲期间退出")
            elapsed = round(time.monotonic() - begin, 4)
            check(owners(ssh) == clients, "空闲后驱动映射改变")
            for token in (5, 9, 13):
                with queued(token, 1):
                    pass
            with queued(17, 1):
                src.write(b"Q")
                src.flush()
                check(status(b"LIVE_DRAIN") == {"active": 1}, "未观察到停止接入时仍有一条队列")
                drain = offline(ssh, root, node["entry"], folder / "draining.log")
                check(
                    owners(ssh) == clients and proc.poll() is None, "未等活动应用完成就释放了窗口"
                )
            stop = status(b"LIVE_STOP")
            closed = status(b"MUX_CLOSED")
            check(
                stop["sessions"] == len(rows) == 8
                and stop["pings"] >= max(0, idle // 10 - 1)
                and closed["active"] == 2
                and closed["released"] == closed["guards"] == 1
                and closed["queries"] == len(rows) + 1,
                "心跳、窗口或退出计数错误",
            )
            check(not out.read() and out.channel.recv_exit_status() == 0, "客体服务退出异常")
            payload, _ = proc.communicate(timeout=15)
            check(proc.returncode == 0 and not payload, "持续运行不应回传原始验收数据")
        finally:
            src.close()
            out.channel.close()
            if proc and proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    check(not owners(ssh), "窗口客户端未清理")
    host = folder / "host.log"
    check(counters(host, "LIVE_STOP") == stop, "两端的停止状态不同")
    check(
        [r["slot"] for r in rows] == [2, 6, 10, 1, 5, 9, 13, 17]
        and len({r["client"] for r in rows}) == 8,
        "进程或完成次序有误",
    )
    threads = verify_logs(folder, rows, refs, node)
    return {
        "windows_pid": proc.pid,
        "ready": ready,
        "client": clients[0],
        "threads": threads,
        "sessions": rows,
        "full": busy,
        "idle_seconds": elapsed,
        "draining": drain,
        "stopped": stop,
        "closed": closed,
        "host_log_sha256": digest(host),
        "service_log_sha256": digest(trace),
        "baseline_sha256": digest(BASELINE),
    }


def foreground(ssh, sftp, cfg, root, binaries, folder, node, slots, *, trial=False):
    check(not owners(ssh), "已有服务占用窗口")
    app = package(
        ssh, sftp, root, binaries, native_base=True, provider=True, offscreen=True, seed=36
    )
    app_identity(sftp, app, binaries, 36)
    argv = [root + "/gpu-provider", cfg["peer"], cfg["host_ip"], str(slots), "--live"]
    src, out, err = ssh.exec_command(shlex.join(argv), timeout=60)
    proc = None
    with (folder / "frontend.log").open("xb") as log, (folder / "backend.log").open("xb") as diag:
        try:
            hello = err.readline().encode()
            log.write(hello)
            endpoint = select_peer(hello.strip(), cfg)
            proc = subprocess.Popen(
                [HOST, "36", "--vmnet-live", str(slots), cfg["host_ip"], endpoint],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=diag,
                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP,
            )
            data = err.readline().encode()
            log.write(data)
            ready = fields(data.strip(), b"MUX_READY")
            check(
                ready["entry"] == node["entry"]
                and ready["slots"] == slots
                and len(owners(ssh)) == 1,
                "图形服务没有就绪",
            )
            print("临时应用", app, "客体服务", ready["pid"], "宿主服务", proc.pid, flush=True)
            if trial:
                path = folder / "trial"
                path.mkdir()
                app_run(ssh, sftp, app, 1, path, lambda: None)
                check(
                    counters(path / "client.log", "METAL_QUEUE")["completed"] == 1327,
                    "试运行未完成",
                )
            else:
                print("服务已就绪。按 Ctrl+C 停止接入并等待现有应用退出。", flush=True)
                try:
                    while proc.poll() is None and not out.channel.exit_status_ready():
                        if out.channel.recv_stderr_ready():
                            buf = out.channel.recv_stderr(65536)
                            log.write(buf)
                            log.flush()
                            print(buf.decode(errors="replace"), end="", flush=True)
                        else:
                            time.sleep(0.1)
                    raise RuntimeError("图形服务提前退出")
                except KeyboardInterrupt:
                    print("正在等待现有应用退出", flush=True)
            src.write(b"Q")
            src.flush()
            out.channel.settimeout(None)
            log.write(err.read())
            check(
                not out.read()
                and out.channel.recv_exit_status() == 0
                and proc.wait(timeout=15) == 0,
                "持续服务没有正常结束",
            )
        finally:
            src.close()
            out.channel.close()
            if proc and proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    check(not owners(ssh), "服务仍然占有驱动窗口")
    stop = counters(folder / "frontend.log", "LIVE_STOP")
    check(stop == counters(folder / "backend.log", "LIVE_STOP"), "持续服务退出记录不同")
    return {"ready": ready, "stop": stop, "windows_pid": proc.pid, "trial": trial}


def execute(ssh, cfg, mode, idle, slots):
    folder = CACHE / datetime.now().strftime("tahoe-live-%Y%m%d-%H%M%S-%f")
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
        "vmx_pids": cfg["vmx_pids"],
        "node": node,
        "mode": mode,
        "host_sha256": digest(HOST),
        "reims_revision": REV,
        "sdk": command(ssh, ["/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-version"])
        .decode()
        .strip(),
        "sources": {name: digest(ROOT / "guest-metal" / name) for name in WRAPPERS},
    }
    base = (
        command(ssh, ["/usr/bin/mktemp", "-d", "/private/tmp/vgpu-metal-XXXXXXXX"]).decode().strip()
    )
    check(re.fullmatch(r"/private/tmp/vgpu-metal-[a-zA-Z0-9]{8}", base), "临时目录异常")
    with ssh.open_sftp() as sftp:
        try:
            exe, binaries, plugin = build(ssh, sftp, base, folder)
            root = exe.rsplit("/", 1)[0]
            report.update(
                binaries=binaries, plugin=plugin, build_log_sha256=digest(folder / "make.log")
            )
            report["before"] = inventory(ssh, root)
            report["offline"] = offline(ssh, root, node["entry"], folder / "offline.log")
            if mode == "check":
                report["service"] = run_service(ssh, sftp, cfg, root, binaries, folder, node, idle)
            report["foreground"] = foreground(
                ssh, sftp, cfg, root, binaries, folder, node, slots, trial=mode == "check"
            )
            report["closed"] = offline(ssh, root, node["entry"], folder / "closed.log")
            report["after"] = inventory(ssh, root)
            check(
                guest.boot() == report["boot_session"] and guest.registry("JKVgpuMetal") == node,
                "启动会话或节点发生变化",
            )
        finally:
            cleanup(sftp, base)
    check(
        preflight(require_media=False) == cfg and digest(HOST) == report["host_sha256"],
        "测试机或后端发生变化",
    )
    write(folder / "passed.json", report)
    print("持续服务已退出，临时目录已清理", folder, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument("--slots", type=int, choices=range(1, 5), default=4, help="前台服务并发数")
    parser.add_argument("--idle", type=int, default=96, help="自动验收时所有应用退出后的空闲秒数")
    parser.add_argument("mode", choices=["check", "serve"])
    opt = parser.parse_args()
    check(0 <= opt.idle <= 3600, "空闲测试时间超出范围")
    config = preflight(require_media=False)
    with session(config, opt.user, opt.host_key) as client:
        execute(client, config, opt.mode, opt.idle, opt.slots)
