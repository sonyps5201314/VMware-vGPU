"""让多个独立的 Metal 应用同时持有队列，核对窗口分段、进程、线程和 GPU 回读。"""

import re
import shlex
import subprocess
import threading
import time
from concurrent.futures import ThreadPoolExecutor

from client_test import HOST
from metal_batch import inspect_requests, records
from metal_readback import PROFILE_BYTES, verify_reply
from prepare_tahoe import check, digest
from tahoe_metal import counters
from tahoe_ssh import command
from vmnet_metal import captures, compare_session, package, select_peer


def fields(line, prefix):
    check(line.startswith(prefix + b" "), f"图形服务没有发出 {prefix!r}，收到 {line[:128]!r}")
    return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line.decode())}


def owners(ssh):
    result = []
    for cls in ("JKVgpuClient", "JKBootWindow"):
        data = command(ssh, ["/usr/sbin/ioreg", "-r", "-c", cls, "-d", "1"])
        result.extend(
            int(x, 16)
            for x in re.findall(rb"<class " + cls.encode() + rb", id (0x[\da-f]+),", data)
        )
    return result


def abandoned_session(path, up, reply, row, seed):
    client = path / "client.log"
    check(
        counters(client, "METAL_ABANDON") == {"completed": 64, "seed": seed}
        and counters(client, "METAL_APP")["pid"] == row["client"],
        "提前退出应用日志不匹配",
    )
    check(
        not any(
            t in client.read_bytes()
            for t in (b"METAL_WORK_DONE", b"METAL_EXIT_CLOSE", b"METAL_AUTOCLOSE")
        ),
        "应用走了正常结束路径",
    )
    requests = list(records(memoryview(up)[7:]))
    check(
        len(up) == row["up"]
        and len(reply) == row["down"]
        and row["frames"] == len(requests) + 2
        and all(tag != 6 for tag, _, _ in requests),
        "提前退出队列的关闭或收发计数异常",
    )
    batch = inspect_requests(up)
    check(
        sum(tag == 5 for tag, _, _ in requests) + batch["commands"] == 64, "提前退出前提交次数不符"
    )
    partial = verify_reply(reply, seed, rounds=32, with_device=True, abandoned=True)
    return {
        "connection": row,
        "partial": partial,
        "batch": batch,
        "client_log_sha256": digest(client),
    }


def parallel(ssh, sftp, cfg, root, binaries, folder, node, seeds, *, abandon=False):
    from tahoe_provider import app_identity, app_run, report_session

    folder.mkdir()
    count = len(seeds)
    check(
        seeds == [seeds[0] + 17 * i for i in range(count)]
        and 2 <= count <= 4
        and 0 < seeds[0] <= seeds[-1] <= 127,
        "并行应用种子或数量错误",
    )
    check(not owners(ssh), "启动前驱动窗口已被占用")
    apps = []
    identities = []
    for seed in seeds:
        app = package(
            ssh,
            sftp,
            root,
            binaries,
            native_base=True,
            provider=True,
            offscreen=True,
            seed=seed,
            stop_after_copies=abandon and seed == seeds[-1],
        )
        apps.append(app)
        identities.append(app_identity(sftp, app, binaries, seed))
    files = threading.Lock()

    def launch(index):
        return app_run(
            ssh, sftp, apps[index - 1], index, folder / f"app-{index}", lambda: None, files=files
        )[0]

    argv = [root + "/gpu-provider", cfg["peer"], cfg["host_ip"], str(count), "--mux"]
    src, out, err = ssh.exec_command(shlex.join(argv), timeout=35)
    src.close()
    proc = None
    service_log = folder / "provider.log"
    diagnostics = folder / "host.log"
    active = []
    done = {}
    jobs = []

    def line():
        raw = err.readline().encode()
        with service_log.open("ab") as log:
            log.write(raw)
        check(raw, "并行图形服务提前退出")
        return raw.strip()

    with ThreadPoolExecutor(max_workers=count + 1) as pool, diagnostics.open("xb") as diag:
        try:
            endpoint = select_peer(line(), cfg)
            proc = subprocess.Popen(
                [HOST, str(seeds[0]), "--vmnet-mux", str(count), cfg["host_ip"], endpoint],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=diag,
            )
            capture = pool.submit(proc.communicate, timeout=180)
            ready = fields(line(), b"MUX_READY")
            check(
                ready
                == {
                    "pid": ready["pid"],
                    "entry": node["entry"],
                    "type": 0x4A4B0001,
                    "abi": 1,
                    "bytes": 393216,
                    "stride": 98304,
                    "slots": count,
                },
                "服务映射的设备或大小错误",
            )
            clients = owners(ssh)
            check(len(clients) == 1, "图形服务必须只持有一个驱动窗口")
            began = time.monotonic()
            for index, seed in enumerate(seeds, 1):
                (folder / f"app-{index}").mkdir()
                jobs.append(pool.submit(launch, index))
                info = fields(line(), b"MUX_ACTIVE")
                check(
                    info["slot"] == info["live"] == index
                    and info["seed"] == seed
                    and info["offset"] == ready["stride"] * (index - 1),
                    "没有同时激活独立队列",
                )
                active.append(info)
                print("并行队列", info, flush=True)
            check(len({a["client"] for a in active} | {ready["pid"]}) == count + 1, "应用进程重复")
            check(owners(ssh) == clients, "多进程绘制期间驱动映射发生变化")
            for _ in seeds:
                marker = line()
                cancelled = marker.startswith(b"MUX_CANCEL ")
                row = fields(marker, b"MUX_CANCEL" if cancelled else b"MUX_DONE")
                i = row["slot"]
                check(cancelled == (abandon and i == count), "队列提前退出情况不符")
                check(
                    1 <= i <= count
                    and i not in done
                    and row["client"] == active[i - 1]["client"]
                    and row["overlapping"] > 0,
                    "队列没有并行提交或退出顺序异常",
                )
                row["elapsed_sec"] = jobs[i - 1].result(timeout=15)
                check(
                    (row["after_cancel"] > 0) == (abandon and not cancelled),
                    "应用退出后其余队列没有继续发出提交请求",
                )
                expected = (
                    row["up"]
                    - 15
                    + 12 * (row["frames"] - 2 - int(cancelled))
                    + row["down"]
                    - 1
                    - PROFILE_BYTES
                )
                check(row["staged"] == expected, "实际穿过驱动分段的数据量错误")
                done[i] = row
            group_seconds = round(time.monotonic() - began, 5)
            closed = fields(line(), b"MUX_CLOSED")
            check(
                closed["active"] == count
                and 2 <= closed["inflight"] <= count
                and closed["guards"] == closed["released"] == 1
                and closed["queries"] == count,
                "没有同时在途的请求，或映射边界和退出状态错误",
            )
            check(not out.read() and out.channel.recv_exit_status() == 0, "并行图形服务退出异常")
            raw, _ = capture.result(timeout=20)
            check(proc.returncode == 0, "Windows 并行后端退出异常")
        finally:
            out.channel.close()
            if proc and proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
    check(not owners(ssh), "驱动窗口没有释放")
    diagnostics_data = diagnostics.read_bytes().splitlines()
    check(sum(l.startswith(b"VMNET_QUEUE ") for l in diagnostics_data) == 1, "需要单一 VMnet 连接")
    workers = [
        re.fullmatch(rb"MUX_WORKER slot=(\d+) seed=(\d+) thread=ThreadId\((\d+)\)", l)
        for l in diagnostics_data
        if l.startswith(b"MUX_WORKER ")
    ]
    check(len(workers) == count and all(workers), "Windows 渲染线程记录错误")
    threads = {int(w[1]): int(w[3]) for w in workers}
    check(
        len(set(threads.values())) == count
        and all(1 <= int(w[1]) <= count and int(w[2]) == seeds[int(w[1]) - 1] for w in workers),
        "渲染线程或种子重复",
    )
    results = []
    stopped = None
    for i, (up, reply) in enumerate(captures(raw, count), 1):
        path = folder / f"app-{i}"
        row = done[i]
        cancelled = abandon and i == count
        status = "MUX_CANCEL" if cancelled else "MUX_DONE"
        check(
            diagnostics_data.count(
                f"{status} slot={i} frames={row['frames']} up={row['up']} down={row['down']}".encode()
            )
            == 1,
            "宿主与服务收发计数不同",
        )
        prefix = f"MUX_TRACE slot={i} ".encode()
        trace = [l[len(prefix) :] for l in diagnostics_data if l.startswith(prefix)]
        check(len(trace) == (1 if cancelled else 5), "单队列统计不完整")
        (path / "host.log").write_bytes(b"\n".join(trace) + b"\n")
        check(
            app_identity(sftp, apps[i - 1], binaries, seeds[i - 1]) == identities[i - 1],
            "应用文件变化",
        )
        if cancelled:
            stopped = abandoned_session(path, up, reply, row, seeds[i - 1])
        else:
            results.append(report_session(path, row, up, reply, node, seeds[i - 1], pooled=True))
    identifiers = sorted(r["transport"]["pipeline_wire_identifier"] for r in results)
    check(
        len(results) == count - int(abandon) and identifiers == list(range(1, len(results) + 1)),
        "图形上下文的管线标识没有彼此分离",
    )
    for key in (
        "readback_sha256",
        "draw_sha256",
        "texture_sha256",
        "resident_sha256",
        "async_sha256",
    ):
        check(
            len({r["transport"][key] for r in results}) == len(results),
            "各队列独立数据需要不同的摘要",
        )
    if abandon:
        check(next(iter(done)) == count and stopped, "故障发生时没有其他队列在运行")
    return {
        "windows_pid": proc.pid,
        "group_sec": group_seconds,
        "threads": threads,
        "ready": ready,
        "active": active,
        "closed": closed,
        "driver_client": clients[0],
        "closed_clients": 0,
        "runs": results,
        "app_files": identities,
        "completion_order": list(done),
        "abandoned": stopped,
        "host_log_sha256": digest(diagnostics),
        "service_log_sha256": digest(service_log),
    }


def verify_parallel(ssh, sftp, cfg, exe, binaries, folder, node, reference, count):
    from tahoe_metal import run_queue

    seeds = [reference["seed"] + 17 * i for i in range(count)]
    result = parallel(ssh, sftp, cfg, exe.rsplit("/", 1)[0], binaries, folder, node, seeds)
    controls = []
    for i, run in enumerate(result["runs"]):
        actual = run["transport"]
        if i == 0:
            baseline = reference
        else:
            baseline, queue = run_queue(
                ssh, folder / f"reference-{i + 1}", exe, "process", seeds[i]
            )
            controls.append({"transport": baseline, "queue": queue})
        compare_session(baseline, actual, actual["pipeline_wire_identifier"])
    result["extra_controls"] = controls
    recovery = parallel(
        ssh,
        sftp,
        cfg,
        exe.rsplit("/", 1)[0],
        binaries,
        folder / "abandon",
        node,
        seeds,
        abandon=True,
    )
    for i, run in enumerate(recovery["runs"]):
        actual = run["transport"]
        baseline = reference if i == 0 else controls[i - 1]["transport"]
        compare_session(baseline, actual, actual["pipeline_wire_identifier"])
    result["early_exit_test"] = recovery
    return result
