"""验证在后端就绪前已经运行的普通应用能否通过 Metal 设备加入通知提交工作。"""

import shlex
from contextlib import contextmanager

from prepare_tahoe import ROOT, check, digest
from tahoe_launchd import loaded
from tahoe_metal import counters
from tahoe_multiplex import fields, owners
from tahoe_system_metal import check_session


@contextmanager
def waiting(g, s, base, folder, state):
    details = state["waiting_client"] = {}
    src = ROOT / "guest-metal/SystemClient.m"
    path = base + "/SystemClient.m"
    exe = base + "/waiting-client"
    s.put(str(src), path)
    check(
        digest(src) == g.read("/usr/bin/shasum", "-a", "256", path).split()[0], "客户端传输不一致"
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
        path,
        "-framework",
        "Foundation",
        "-framework",
        "Metal",
        "-o",
        exe,
    )
    symbols = g.read("/usr/bin/xcrun", "nm", "-u", exe)
    check(
        "_MTLCopyAllDevicesWithObserver" in symbols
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
        "观察程序必须独立使用系统设备 API",
    )
    details["src"] = digest(src)
    details["binary"] = g.read("/usr/bin/shasum", "-a", "256", exe).split()[0]
    details["imports"] = symbols.splitlines()
    check(not loaded(g) and not owners(g.ssh), "观察程序启动前已有绘图服务")
    mode = "--wait-at-boot" if "prelogin" in state else "--wait-for-device"
    source, out, err = g.ssh.exec_command(shlex.join([exe, mode]), timeout=18)
    data = b""
    try:
        data = out.readline().encode() + out.readline().encode()
        pid = fields(data.splitlines()[0], b"SYSTEM_CLIENT")["pid"]
        check(
            fields(data.splitlines()[1], b"SYSTEM_WAIT") == {"pid": pid, "count": 0}
            and not out.channel.exit_status_ready(),
            "设备发布前已经发现可用的 GPU 或观察程序提前退出",
        )
        details["pid"] = pid
        print("观察程序已在无设备时订阅 Metal 通知", pid, flush=True)

        def submit(entry):
            nonlocal data
            source.write(b"G")
            source.flush()
            data += out.read()
            details["status"] = out.channel.recv_exit_status()
            data += err.read()
            log = folder / "waiting.txt"
            log.write_bytes(data)
            details["log"] = digest(log)
            details["added"] = counters(log, "SYSTEM_ADDED")
            print("服务上线后同一程序报告", details["added"], "退出", details["status"], flush=True)
            if details["status"] == 0:
                check(
                    details["added"]
                    == {"pid": pid, "announced": entry, "current": entry, "count": 1}
                    and counters(log, "SYSTEM_COPY") == {"bytes": 49152, "commands": 3},
                    "观察进程与 GPU 的回执不匹配",
                )

        yield submit
    finally:
        source.close()
        out.channel.close()
        (folder / "waiting.txt").write_bytes(data)


def receipt(folder, state):
    info = state["waiting_client"]
    entry = state["node"]["IORegistryEntryID"]
    pid = info["pid"]
    log = folder / "waiting.txt"
    check(
        info["status"] == 0
        and info["log"] == digest(log)
        and counters(log, "SYSTEM_CLIENT") == {"pid": pid}
        and counters(log, "SYSTEM_WAIT") == {"pid": pid, "count": 0}
        and counters(log, "SYSTEM_ADDED")
        == {"pid": pid, "announced": entry, "current": entry, "count": 1}
        and counters(log, "SYSTEM_COPY") == {"commands": 3, "bytes": 49152},
        "观察进程没有收到设备加入通知并完成 GPU 提交",
    )
    provider = folder / "provider.log"
    if not provider.exists():
        provider = folder / "provider.txt"
    peers = [
        fields(line, b"SYSTEM_QUEUE")
        for line in provider.read_bytes().splitlines()
        if line.startswith(b"SYSTEM_QUEUE ")
    ]
    (peer,) = [r for r in peers if r["client"] == pid]
    check(peer["uid"] == state["launchd"]["owner"], "绘图队列用户不符")
    return check_session(folder, log, entry, peer["slot"], 3, 0, 49152, 49152)
