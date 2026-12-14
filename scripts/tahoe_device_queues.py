"""核对一个系统 Metal 设备上的两条队列、共享资源和独立回执。"""

from prepare_tahoe import ROOT, check, digest
from tahoe_metal import counters
from tahoe_multiplex import fields


def measure(rows, first, second, log=None):
    def one(tag):
        entries = [fields(r, tag) for r in rows if r.startswith(tag + b" ")]
        check(len(entries) == 1, f"缺少唯一的 {tag!r} 记录")
        return entries[0]

    created = one(b"METAL_SECOND_OPEN")
    queues = one(b"METAL_QUEUES")
    work = one(b"RGFX07")
    check(
        0 < queues["primary"] < queues["secondary"] == created["queue"]
        and created["primary_sq"] + 0x20000 == created["primary_cq"]
        and created["primary_sq"] + 0x80000 == created["sq"]
        and created["sq"] + 0x20000 == created["cq"]
        and work["fences"] == 16
        and work["submits"] == first + second
        and queues["first_count"] == first
        and queues["second_count"] == second
        and min(queues["first_gpu_ns"], queues["second_gpu_ns"]) > 0
        and queues["first_gpu_ns"] + queues["second_gpu_ns"] == work["gpu_ns"],
        "两条队列的环地址、提交数或 GPU 回执错误",
    )
    if log:
        client = counters(log, "METAL_QUEUES")
        check(
            client
            == {k: queues[k] for k in ("primary", "secondary", "first_count", "second_count")},
            "应用和宿主的队列记录不符",
        )
    return {"rings": created, "queues": queues}


def run(g, s, base, folder, entry):
    source = ROOT / "guest-metal/DeviceQueues.m"
    path = base + "/DeviceQueues.m"
    exe = base + "/device-queues"
    s.put(str(source), path)
    check(digest(source) == g.read("/usr/bin/shasum", "-a", "256", path).split()[0], "源码传输有误")
    g.read(
        "/usr/bin/xcrun",
        "clang",
        "-arch",
        "x86_64",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fobjc-arc",
        path,
        "-framework",
        "Foundation",
        "-framework",
        "Metal",
        "-o",
        exe,
    )
    imports = g.read("/usr/bin/xcrun", "nm", "-u", exe)
    check(
        "_MTLCreateSystemDefaultDevice" in imports
        and not any(
            s in imports for s in ("Rgfx", "JKIOGPU", "_IOService", "_dlopen", "_dlsym", "_socket")
        ),
        "双队列程序没有独立使用系统默认设备",
    )
    rc, out, err = g.execute([exe], timeout=35, allow_failure=True)
    log = folder / "queues.txt"
    log.write_bytes((out + err).encode())
    check(rc == 0 and counters(log, "DEVICE_QUEUES")["entry"] == entry, "双队列应用未完成")
    return {
        "source": digest(source),
        "binary": g.read("/usr/bin/shasum", "-a", "256", exe).split()[0],
        "imports": imports.splitlines(),
        "log": digest(log),
        "status": rc,
        "delayed": 96,
    }


def verify(folder, report):
    def saved(name):
        p = folder / (name + ".log")
        return p if p.is_file() else p.with_suffix(".txt")

    host, provider, log = saved("host"), saved("provider"), folder / "queues.txt"
    test = report["queue_client"]
    delay = test.get("delayed", 0)
    check(delay in (0, 96), "未识别的延后提交组")
    if delay:
        check(counters(log, "QUEUE_DELAY") == {"later": delay}, "缺少另一队列持续工作的记录")
    count = 516 + delay
    client = counters(log, "DEVICE_QUEUES")
    check(
        test["status"] == 0
        and digest(log) == test["log"]
        and digest(host) == report["host_sha256"]
        and digest(provider) == report["provider_sha256"]
        and report["node"]["IORegistryEntryID"]
        == client["entry"]
        == counters(log, "METAL_POOLED")["entry"]
        and counters(log, "QUEUE_HANDOFF") == {"held": 1, "transfers": 2, "bytes": 8192}
        and counters(log, "QUEUE_PARALLEL")
        == {"rounds": 256, "callbacks": count, "errors": 0, "checked": count * 4096}
        and counters(log, "METAL_EXIT_CLOSE")["commands"] == count,
        "双队列程序身份、配额、回调或字节核对失败",
    )
    lines = provider.read_bytes().splitlines()

    def peer(tag):
        matches = [fields(line, tag) for line in lines if line.startswith(tag + b" ")]
        (item,) = [r for r in matches if r["client"] == client["pid"]]
        return item

    token = peer(b"SYSTEM_QUEUE")["slot"]
    end = peer(b"MUX_DONE")
    prefix = f"MUX_TRACE slot={token} ".encode()
    rows = [
        line[len(prefix) :] for line in host.read_bytes().splitlines() if line.startswith(prefix)
    ]
    result = measure(rows, 258, 258 + delay, log)
    (stats,) = [fields(r, b"RGFX07") for r in rows if r.startswith(b"RGFX07 ")]
    service = counters(log, "METAL_SERVICE")
    releases = [
        fields(r, b"LIVE_RELEASE")
        for r in host.read_bytes().splitlines()
        if r.startswith(b"LIVE_RELEASE ")
    ]
    (release,) = [r for r in releases if r["token"] == token]
    check(
        service["commands"] == stats["submits"] == count
        and service["created"] == service["released"] == 19
        and service["upload"] == stats["upload"] == 8192
        and service["readback"] == stats["readback"] == count * 4096
        and service["gpu_ns"] == stats["gpu_ns"]
        and service["interrupts"] == counters(log, "METAL_IRQ")["received"]
        and end["slot"] == token
        and end["frames"] == release["frames"]
        and end["down"] == release["down"]
        and release["cancelled"] == 0,
        "队列完成数、读回或回收记录不符",
    )
    return result | {"client": client, "service": service, "slot": token, "host": stats}
