"""通过三个独立的系统 Metal 客户端检验失败隔离、同槽位复用和存活队列。"""

import shlex

from prepare_tahoe import ROOT, check, digest
from tahoe_metal import counters
from tahoe_multiplex import fields


def exercise(g, s, base, folder, entry, renew):
    source = ROOT / "guest-metal/QueueIsolation.m"
    path = base + "/QueueIsolation.m"
    exe = base + "/queue-isolation"
    s.put(str(source), path)
    check(
        digest(source) == g.read("/usr/bin/shasum", "-a", "256", path).split()[0],
        "隔离程序传输不一致",
    )
    g.read(
        "/usr/bin/xcrun",
        "clang",
        "-arch",
        "x86_64",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fobjc-arc",
        "-framework",
        "Metal",
        "-framework",
        "Foundation",
        "-framework",
        "IOSurface",
        path,
        "-o",
        exe,
    )
    imports = g.read("/usr/bin/xcrun", "nm", "-u", exe)
    check(
        "_MTLCreateSystemDefaultDevice" in imports
        and not any(
            key in imports
            for key in ("Rgfx", "JKIOGPU", "_IOService", "_dlopen", "_dlsym", "_socket")
        ),
        "隔离程序没有独立使用系统设备 API",
    )
    result = {
        "source": digest(source),
        "binary": g.read("/usr/bin/shasum", "-a", "256", exe).split()[0],
        "imports": imports.splitlines(),
        "clients": {},
    }

    def record(mode, rc, data):
        log = folder / (mode + ".txt")
        log.write_bytes(data)
        check(
            rc == 0 and counters(log, "QUEUE_ACTIVE")["entry"] == entry, f"客户端 {mode} 运行异常"
        )
        result["clients"][mode] = {"status": rc, "sha256": digest(log)}

    renew()
    hold, alive, report = g.ssh.exec_command(shlex.join([exe, "hold"]), timeout=40)
    try:
        first = alive.readline()
        check(
            first.startswith("QUEUE_ACTIVE ") and not alive.channel.exit_status_ready(),
            "保留队列未就绪",
        )
        for mode in ("line", "reuse"):
            rc, out, err = g.execute([exe, mode], timeout=40, allow_failure=True)
            record(mode, rc, (out + err).encode())
            renew()
        hold.write(b"G")
        hold.flush()
        data = first.encode() + alive.read() + report.read()
        record("hold", alive.channel.recv_exit_status(), data)
    finally:
        hold.close()
        alive.channel.close()
    return result


def verify(folder, state):
    def saved(key):
        p = folder / (key + ".log")
        return p if p.is_file() else p.with_suffix(".txt")

    host, provider = saved("host"), saved("provider")
    check(
        digest(host) == state["host_sha256"] and digest(provider) == state["provider_sha256"],
        "服务端日志摘要不匹配",
    )
    back, front = host.read_bytes().splitlines(), provider.read_bytes().splitlines()

    def lookup(lines, tag, **keys):
        rows = [fields(x, tag) for x in lines if x.startswith(tag + b" ")]
        matches = [r for r in rows if all(r[k] == v for k, v in keys.items())]
        check(len(matches) == 1, f"缺少唯一的 {tag!r} 记录")
        return matches[0]

    clients = {}
    for mode in ("hold", "line", "reuse"):
        log = folder / (mode + ".txt")
        meta = state["isolation"]["clients"][mode]
        client = counters(log, "QUEUE_ACTIVE")
        pid = client["pid"]
        check(
            meta["status"] == 0
            and digest(log) == meta["sha256"]
            and client["entry"]
            == counters(log, "METAL_POOLED")["entry"]
            == state["node"]["IORegistryEntryID"]
            and pid != int(state["window_server"]),
            "应用身份、状态或设备不符",
        )
        start = lookup(front, b"MUX_ACTIVE", client=pid)
        token = start["slot"]
        peer = lookup(front, b"SYSTEM_QUEUE", client=pid)
        check(
            peer["slot"] == token and peer["uid"] == state["launchd"]["owner"],
            "绘图服务连接身份错误",
        )
        rows = [
            x.split(b" ", 2)[2] for x in back if x.startswith(f"MUX_TRACE slot={token} ".encode())
        ]
        if mode == "line":
            rejected = lookup(back, b"LIVE_REJECT", token=token)
            finished = lookup(front, b"MUX_REJECT", slot=token)
            errors = [
                fields(x, b"QUEUE_ERROR")
                for x in log.read_bytes().splitlines()
                if x.startswith(b"QUEUE_ERROR ")
            ]
            check(
                finished["client"] == pid
                and rejected["op"] == 5
                and rejected["seq"] + 1 == finished["frames"]
                and rejected["down"] == finished["down"]
                and errors
                == [{"index": i, "callbacks": 1, "status": 5, "code": 1} for i in range(2)]
                and counters(log, "QUEUE_UNCHANGED")
                == {"surface": 131072, "buffer": 4096, "same": 1}
                and counters(log, "METAL_ABORT") == {"completed": 1, "errors": 2}
                and not any(x.startswith(b"RGFX07 ") for x in rows)
                and not any(
                    x in log.read_bytes() for x in (b"METAL_EXIT_CLOSE ", b"METAL_SERVICE ")
                ),
                "失败命令未得到正确错误回执或出现错误写回",
            )
            clients[mode] = {"start": start, "end": finished, "errors": errors, "host": rejected}
        else:
            status = lookup(front, b"MUX_DONE", slot=token)
            release = lookup(back, b"LIVE_RELEASE", token=token)
            stats = lookup(rows, b"RGFX07")
            svc = counters(log, "METAL_SERVICE")
            check(
                status["client"] == pid
                and not release["cancelled"]
                and release["frames"] == status["frames"]
                and release["down"] == status["down"]
                and status["after_cancel"] == (32 if mode == "hold" else 33)
                and counters(log, "QUEUE_SURVIVED") == {"pid": pid, "commands": 33, "bytes": 135168}
                and counters(log, "METAL_EXIT_CLOSE")["commands"]
                == svc["commands"]
                == stats["submits"]
                == 33
                and svc["created"] == svc["released"] == 9
                and svc["readback"] == stats["readback"] == 135168
                and svc["gpu_ns"] == stats["gpu_ns"] > 0,
                "保留队列或复用队列未能完成故障后的 GPU 工作",
            )
            clients[mode] = {"start": start, "end": status, "host": stats}

    a, b, c = (clients[k]["start"] for k in ("hold", "line", "reuse"))
    check(
        len({v["client"] for v in (a, b, c)}) == 3
        and a["offset"] != b["offset"] == c["offset"]
        and b["slot"] + 4 == c["slot"]
        and b["live"] == c["live"] == 2,
        "保留会话、拒绝会话与复用槽位的时序不符",
    )
    return clients
