"""在提供程序上线之前取得系统设备，保留该对象到上线后检查真实 GPU 提交。"""

import json
import re
import shlex
from contextlib import contextmanager

from prepare_tahoe import ROOT, check, digest
from tahoe_catalog import observer
from tahoe_launchd import loaded
from tahoe_metal import counters
from tahoe_multiplex import fields, owners
from tahoe_system_metal import check_session


def same_device(sample, entry):
    return sample["default"].get("id") == entry and [x["id"] for x in sample["devices"]] == [entry]


@contextmanager
def retained(g, s, base, folder, state):
    entry = state["node"]["IORegistryEntryID"]
    details = state["early_client"] = {}
    src = ROOT / "guest-metal/SystemClient.m"
    path = base + "/SystemClient.m"
    exe = base + "/early-client"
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
        "应用没有独立使用系统设备 API",
    )
    details["src"] = digest(src)
    details["binary"] = g.read("/usr/bin/shasum", "-a", "256", exe).split()[0]
    details["imports"] = symbols.splitlines()
    check(not loaded(g) and not owners(g.ssh), "早期客户端启动前已有绘图服务")
    details["offline"] = True
    log = folder / "held.txt"
    with observer(g, base) as (before, sample):
        details["before"] = before
        check(same_device(before, entry), "观察者在绘图服务启动前没有获取设备")
        source, out, err = g.ssh.exec_command(shlex.join([exe, "--hold"]), timeout=25)
        data = b""
        try:
            for _ in range(6):
                line = out.readline().encode()
                if not line:
                    break
                data += line
                if line.startswith(b"SYSTEM_HELD "):
                    break
            if not data.splitlines() or not data.splitlines()[-1].startswith(b"SYSTEM_HELD "):
                raise ValueError("旧应用未能在服务启动前保留设备")
            held = fields(data.splitlines()[-1], b"SYSTEM_HELD")
            check(
                held["entry"] == entry
                and not out.channel.exit_status_ready()
                and not owners(g.ssh),
                "提前建立了绘图队列或设备不符",
            )
            details["held"] = held
            print("绘图服务启动前已保留系统设备", held, flush=True)

            def resume():
                nonlocal data
                details["online"] = sample()
                check(
                    same_device(details["online"], entry)
                    and details["online"]["pid"] == before["pid"],
                    "同一观察进程在服务上线后失去设备",
                )
                source.write(b"G")
                source.flush()
                data += out.read()
                details["status"] = out.channel.recv_exit_status()
                data += err.read()
                log.write_bytes(data)
                check(
                    details["status"] == 0
                    and counters(log, "SYSTEM_RESUME") == held
                    and counters(log, "SYSTEM_COPY") == {"bytes": 49152, "commands": 3},
                    "保留的设备未能执行缓冲复制",
                )
                details["log"] = digest(log)
                print("同一设备和进程完成三次 GPU 复制", flush=True)

            yield resume
        finally:
            source.close()
            if not log.exists():
                log.write_bytes(data + (err.read() if out.channel.exit_status_ready() else b""))
            out.channel.close()


def verify_execution(folder, state):
    details = state["early_client"]
    held = details["held"]
    log = folder / "held.txt"
    entry = state["main_device"]
    text = log.read_bytes()
    profile = state["boot_profile"]
    check(
        details["offline"]
        and details["status"] == 0
        and digest(log) == details["log"]
        and counters(log, "SYSTEM_HELD") == counters(log, "SYSTEM_RESUME") == held
        and counters(log, "SYSTEM_CLIENT") == {"pid": held["pid"]}
        and entry == held["entry"] == counters(log, "SYSTEM_DEFAULT")["id"]
        and counters(log, "SYSTEM_COPY") == {"bytes": 49152, "commands": 3}
        and counters(log, "METAL_EARLY") == {"entry": entry, "endpoint": state["backend"]["entry"]}
        and re.findall(rb"^METAL_PROFILE sha256=([0-9a-f]{64})$", text, re.MULTILINE)
        == [profile["sha256"].encode()]
        and profile["host"] == state["host_binary_sha256"]
        and profile["plist"] == state["signed"]["Contents/Info.plist"]
        and same_device(details["before"], entry)
        and same_device(details["online"], entry)
        and details["before"]["pid"] == details["online"]["pid"],
        "启动前后设备、进程、能力或日志不一致",
    )
    peers = [
        fields(line, b"SYSTEM_QUEUE")
        for line in (folder / "provider.log").read_bytes().splitlines()
        if line.startswith(b"SYSTEM_QUEUE ")
    ]
    (peer,) = [r for r in peers if r["client"] == held["pid"]]
    check(peer["uid"] == profile["uid"] == state["launchd"]["owner"], "绘图队列所属用户错误")
    return check_session(folder, log, entry, peer["slot"], 3, 0, 49152, 49152)


def verify(folder):
    state = json.loads((folder / "stopped.json").read_bytes())
    arm = json.loads((folder / "boot/armed.json").read_bytes())
    check(
        arm["boot"] != state["boot"] == state["boot_after"]
        and state["clean_checkout"]
        and state["boot_profile"] == arm["preload"]["boot_profile"]
        and state["signed"] == arm["preload"]["signed"]
        and state["removed"]
        and state["withdrawn"]
        and state["launchd"]["removed"]
        and not state["nodes"]
        and not state["clients"]
        and not state["final"]["devices"]
        and state["host_sha256"] == digest(folder / "host.log")
        and state["provider_sha256"] == digest(folder / "provider.log"),
        "启动与撤销证据不完整",
    )
    result = verify_execution(folder, state)
    check(result == state["early_execution"], "GPU 回执与归档不符")
    return result
