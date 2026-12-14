"""专用 Tahoe 的冷启动诊断。客体配置和 VMX 分阶段进行，可单独恢复。"""

import argparse
import copy
import hashlib
import json
import os
import plistlib
import re
import socket
import stat
import subprocess
import time
import uuid
from pathlib import Path

from prepare_tahoe import CACHE, check, digest
from tahoe_driver import Guest, exclusive, write
from tahoe_runtime import VM, settings, status, vmx_pids

VMX = VM / "macos.vmx"
OC = "/Volumes/OPENCORE/EFI/OC/config.plist"
GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
PORT = 48864
BACKUP = CACHE / "tahoe-debug"
SERIAL = "jk-tahoe-console.log"
ADDED = ("-v", "serial=1", "debug=0x8")
CHANGES = {
    "serial0.present": "TRUE",
    "serial0.startConnected": "TRUE",
    "serial0.fileName": SERIAL,
    "answer.msg.serial.file.open": "Append",
    "debugStub.listen.guest64": "TRUE",
    "debugStub.listen.guest64.remote": "FALSE",
    "debugStub.port.guest64": str(PORT),
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def boot_config(original):
    plist = plistlib.loads(original)
    wanted = copy.deepcopy(plist)
    debug = wanted["Misc"]["Debug"]
    check(
        wanted["Misc"]["Serial"]["Init"] and debug["Target"] == debug["DisplayLevel"] == 0,
        "已有自定义 OpenCore 日志设置，请核对",
    )
    args = plist["NVRAM"]["Add"][GUID]["boot-args"]
    check(
        "boot-args" in plist["NVRAM"]["Delete"][GUID]
        and not any(s == "-v" or s.startswith(("debug=", "serial=")) for s in args.split()),
        "已有引导调试参数，未改写",
    )
    text = original
    for key, value in (("Target", 9), ("DisplayLevel", 0x80000042)):
        debug[key] = value
        text, n = re.subn(
            rb"(<key>" + key.encode() + rb"</key>\s*<integer>)0(</integer>)",
            lambda m, v=value: m[1] + str(v).encode() + m[2],
            text,
        )
        check(n == 1, "OpenCore 调试字段不唯一")
    wanted["NVRAM"]["Add"][GUID]["boot-args"] = args + " " + " ".join(ADDED)
    check(text.count(args.encode()) == 1, "引导参数与原始文本不一致")
    text = text.replace(args.encode(), wanted["NVRAM"]["Add"][GUID]["boot-args"].encode())
    check(plistlib.loads(text) == wanted, "引导配置出现预期之外的变化")
    return text


def change_boot(g, restore=False):
    check(g.read("/usr/bin/uname", "-m") == "x86_64", "架构不符")
    from tahoe_boot_display import inspect
    from tahoe_catalog import exposed, owners
    from tahoe_launchd import loaded
    from tahoe_metal import console_ready

    console_ready(g.ssh)
    check(not (inspect(g) or exposed(g) or loaded(g) or owners(g.ssh)), "有运行中的图形任务")
    with g.ssh.open_sftp() as s:
        check(s.normalize(OC) == OC and stat.S_ISREG(s.lstat(OC).st_mode), "未找到原 OpenCore 配置")
        with s.open(OC, "rb") as f:
            data = f.read()
        backup = BACKUP / "original.plist"
        if not backup.exists():
            check(
                not restore
                and sha(data) == "25f4512a4ed989c401e9d978ff2bc327ac794d08881e2a43a6da9ba7ddb57ff6",
                "未识别的 Tahoe 引导配置",
            )
            BACKUP.mkdir(parents=True, exist_ok=True)
            with backup.open("xb") as f:
                f.write(data)
        original = backup.read_bytes()
        changed = boot_config(original)
        check(data in (original, changed), "OpenCore 配置已被另外修改")
        target = original if restore else changed
        if target != data:
            temp = OC + ".jk-" + uuid.uuid4().hex
            with s.open(temp, "wx") as f:
                f.write(target)
            g.read("/usr/bin/plutil", "-lint", temp)
            check(
                g.read("/usr/bin/shasum", "-a", "256", temp).split()[0] == sha(target)
                and g.read("/usr/bin/shasum", "-a", "256", OC).split()[0] == sha(data),
                "交换前配置摘要不符",
            )
            s.posix_rename(temp, OC)
            g.read("/bin/sync")
        with s.open(OC, "rb") as f:
            check(f.read() == target, "引导配置回读不符")
    return {
        "boot": g.boot(),
        "original": sha(original),
        "active": sha(target),
        "changed": data != target,
    }


def edit_vmx(text, restore, original):
    before = settings(text)
    check(
        before.get("serial0.filetype") == "file" and before.get("guestos") == "darwin24-64",
        "VMX 不是目标配置",
    )
    expected = before.copy()
    for key, setting in CHANGES.items():
        lower = key.lower()
        prior = original.get(lower)
        value = prior if restore else setting
        check(before.get(lower) in (prior, setting), "VMX 已另外修改 " + key)
        if lower in before:
            pattern = r"(?mi)^(" + re.escape(key) + r'\s*=\s*)"[^"\r\n]*"([ \t]*)(\r?\n|$)'
            text, n = re.subn(
                pattern,
                lambda m, v=value: m[1] + '"' + v + '"' + m[2] + m[3] if v is not None else "",
                text,
            )
            check(n == 1, "不能唯一定位 " + key)
        elif value is not None:
            eol = "\r\n" if "\r\n" in text else "\n"
            text = text.rstrip("\r\n") + eol + key + ' = "' + value + '"' + eol
        if value is None:
            expected.pop(lower, None)
        else:
            expected[lower] = value
    check(settings(text) == expected, "VMX 出现非诊断项变更")
    return text


def check_offline():
    state = status()
    check(
        not state["running"]
        and not state["vmx_pids"]
        and not (VM / "macos.vmx.lck").exists()
        and not state["diagnostic_efi"]
        and not any(VM.glob("*.vmss")),
        "必须先正常关机，不能在运行或挂起状态下改 VMX",
    )
    return state


def change_vmx(restore=False):
    state = check_offline()
    backup = BACKUP / "original.vmx"
    BACKUP.mkdir(exist_ok=True)
    raw = VMX.read_bytes()
    if not backup.exists():
        cfg = settings(raw.decode("utf8"))
        check(
            not restore
            and not any(k.startswith("debugstub.") for k in cfg)
            and cfg["serial0.present"] == "FALSE"
            and cfg["serial0.startconnected"] == "FALSE"
            and not (VM / SERIAL).exists(),
            "存在未登记的串口或调试器配置",
        )
        with backup.open("xb") as f:
            f.write(raw)
    original = settings(backup.read_text(encoding="utf8"))
    result = edit_vmx(raw.decode("utf8"), restore, original).encode("utf8")
    if not restore:
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", PORT))
    if result != raw:
        check(not vmx_pids() and VMX.read_bytes() == raw, "修改前 VMX 状态变化")
        temp = VM / (VMX.name + "." + uuid.uuid4().hex + ".tmp")
        with temp.open("xb") as f:
            f.write(result)
            f.flush()
            os.fsync(f.fileno())
        temp.replace(VMX)
    check(
        VMX.read_bytes() == result and check_offline()["chains"] == state["chains"],
        "VMX 回读或活动盘链不符",
    )
    return {
        "before": sha(raw),
        "after": sha(result),
        "chains": state["chains"],
        "restored": restore,
    }


def verify_endpoint(pid, connections):
    listeners = [c for c in connections if c["State"] == "Listen"]
    check(
        {r["LocalAddress"] for r in listeners} in ({"127.0.0.1"}, {"127.0.0.1", "::1"})
        and all(r["OwningProcess"] == pid for r in listeners),
        "调试端口未限定到本机目标进程",
    )
    check(all(r["State"] in ("Listen", "TimeWait", "Closed") for r in connections), "已有调试会话")
    return [r["LocalAddress"] for r in listeners]


def endpoint():
    (pid,) = vmx_pids()
    config = settings(VMX.read_text(encoding="utf8"))
    check(all(config.get(k.lower()) == v for k, v in CHANGES.items()), "调试配置不匹配")
    script = f"""$ErrorActionPreference="Stop"
    $rows=Get-NetTCPConnection -LocalPort {PORT}|Select-Object LocalAddress,OwningProcess,@{{n='State';e={{$_.State.ToString()}}}}
    ConvertTo-Json -InputObject @($rows) -Compress"""
    rows = json.loads(
        subprocess.check_output(
            ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script], timeout=15
        )
    )
    return {
        "pid": pid,
        "port": PORT,
        "bind": sorted(verify_endpoint(pid, rows)),
        "cpus": int(config["numvcpus"]),
    }


def markers(console):
    handoff = b"LOG:HANDOFF TO XNU"
    keys = {
        "handoff": handoff,
        "kprintf": b"kprintf initialized",
        "serial": b"Serial mode specified:",
        "kernel": b"Darwin Kernel Version",
        "cpu": b"AppleACPICPU:",
        "root": b"Got boot device =",
        "graphics": b"gfx: Loaded com.vmware.kext.VMwareGfx",
        "bridge": b"JKVgpuBridge ABI",
        "accelerator": b"JKVgpuAccelerator ABI",
        "catalog": b"JKVgpuCatalog ABI",
        "catalog_enter": b"JKVgpuCatalog start enter",
        "catalog_register": b"JKVgpuCatalog registering",
        "control_enter": b"JKVgpuDeviceControl publish enter",
        "control_return": b"JKVgpuDeviceControl publish result=",
        "control_retire": b"JKVgpuDeviceControl retire accepted=",
        "metal": b"JKVgpuMetal ABI",
        "panic": b"panic(cpu ",
    }
    init = console.rfind(b"#[EB|LOG:INIT]")
    start = console.rfind(handoff, max(init, 0))
    result = {"bytes": len(console), "handoffs": console.count(handoff)}
    if start >= 0:
        boot = console[start:]
        if init >= 0:
            result["boot_time"] = (
                console[init:start].splitlines()[0].decode("ascii", "replace").split()[-1]
            )
        version = re.search(rb"Darwin Kernel Version [^\r\n]+", boot)
        if version:
            result["kernel_version"] = version[0].decode("ascii", "replace").strip()
        result["offsets"] = {
            key: start + boot.index(marker) for key, marker in keys.items() if marker in boot
        }
        slide = re.search(rb"KASLR slide: (0x[0-9a-fA-F]+)", boot)
        if slide:
            result["slide"] = slide[1].decode()
    return result


def sample(folder):
    from datetime import datetime

    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    folder.mkdir(parents=True, exist_ok=True)
    output = folder / f"{stamp}.json"
    data = endpoint()
    data["time"] = datetime.now().isoformat()
    data["console"] = current_console()
    debugger = Path(r"D:\msys64\mingw64\bin\gdb.exe")
    check(debugger.is_file(), "找不到宿主 GDB")
    cmds = [
        "set architecture i386:x86-64",
        "set remotetimeout 4",
        f"target remote 127.0.0.1:{PORT}",
    ]
    args = [
        debugger,
        "-nx",
        "-q",
        "-batch",
        "-iex",
        "set auto-load off",
        "-iex",
        "set debuginfod enabled off",
    ]
    for cmd in cmds:
        args.extend(["-ex", cmd])
    driver = Path(__file__).with_name("tahoe_gdb.py").resolve()
    args.extend(["-x", driver])
    try:
        proc = subprocess.run(args, capture_output=True, timeout=25, check=False)
    except subprocess.TimeoutExpired as exc:
        log = (exc.stdout or b"") + (exc.stderr or b"")
        output.with_suffix(".txt").write_bytes(log)
        data.update(raw_sha256=sha(log), timeout_seconds=exc.timeout, detached=False)
        write(output, data)
        raise
    log = proc.stdout + proc.stderr
    output.with_suffix(".txt").write_bytes(log)
    data["raw_sha256"] = sha(log)
    data["detached"] = b"JK_DETACHED" in proc.stdout
    write(output, data)
    check(proc.returncode == 0 and data["detached"], "调试采样没有正常脱离，请检查 " + str(output))
    (record,) = [line[7:] for line in proc.stdout.splitlines() if line.startswith(b"JK_CPU ")]
    data["threads"] = json.loads(record)
    check(
        len(data["threads"]) == len({t["thread"] for t in data["threads"]}) == data["cpus"],
        "未获得全部虚拟 CPU",
    )
    write(output, data)
    return output


def current_console():
    from datetime import datetime

    path = VM / SERIAL
    if not path.exists():
        return {}
    size = path.stat().st_size
    with path.open("rb") as f:
        start = max(0, size - 32 * 1024 * 1024)
        f.seek(start)
        data = f.read()
    result = markers(data)
    result["bytes"] = size
    result["start"] = start
    log = (VM / "vmware.log").read_text("utf8", errors="replace")
    launches = re.findall(
        r"(?m)^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d).*Guest: About to do EFI boot: OpenCore", log
    )
    if launches:
        result["efi"] = launches[-1]
        recent = log.rsplit("Guest: About to do EFI boot: OpenCore", 1)[-1]
        result["sata_ports"] = len(
            set(re.findall(r"AHCI-VMM: sata0:(\d+): Moved to COMRESET state", recent))
        )
    diff = (
        (
            datetime.fromisoformat(result["boot_time"]) - datetime.fromisoformat(launches[-1])
        ).total_seconds()
        if result.get("boot_time") and launches
        else None
    )
    if diff is None or not -2 <= diff <= 180:
        return {
            k: v
            for k, v in result.items()
            if k in ("bytes", "start", "handoffs", "efi", "sata_ports")
        }
    return result


def save_index(g):
    import tahoe_symbols

    meta = current_console()
    db = tahoe_symbols.build(g, meta)
    check(current_console().get("boot_time") == db["boot_time"], "生成符号后引导记录已变化")
    BACKUP.mkdir(exist_ok=True)
    write(BACKUP / "symbols.json", db)
    return {k: db[k] for k in ("boot", "kernel_uuid", "matched_boot_modules")}


def decode(path):
    import tahoe_symbols

    data = json.loads(path.read_bytes())
    check(
        data["detached"] and digest(path.with_suffix(".txt")) == data["raw_sha256"],
        "调试记录未脱离或原始输出发生变化",
    )
    db = json.loads((BACKUP / "symbols.json").read_bytes())
    result = tahoe_symbols.resolve(data, db)
    write(path.with_suffix(".frames.json"), result)
    return result


def describe(path):
    print("采样已脱离", path, flush=True)
    try:
        result = decode(path)
    except (FileNotFoundError, ValueError) as exc:
        print("保留原始采样，暂不解析符号", exc)
        return
    if not result["same_boot"]:
        print("跨启动的内核符号仅作候选，未使用上次的扩展地址")
    for cpu in result["cpus"]:
        labels = []
        for frame in cpu["trace"]:
            if frame.get("symbol"):
                labels.append(frame["symbol"] + "+" + str(frame["delta"]))
            elif frame.get("image"):
                labels.append(frame["image"] + "+" + frame["offset"])
            else:
                labels.append(frame["address"])
        print("线程", cpu["thread"], " ← ".join(labels) or cpu["end"])


class BootWatch:
    """仅在指定 VM 的发布或启动流程已在等待重连时采集，不执行复位。"""

    def __init__(self, folder):
        self.folder = folder / "debug"
        self.started = time.monotonic()
        self.tracked = {}
        self.previous = None
        if (VM / SERIAL).is_file():
            try:
                self.previous = current_console().get("efi")
            except (OSError, ValueError, IndexError):
                pass

    def refresh(self, g):
        try:
            if not (VM / SERIAL).is_file():
                return None
            cfg = settings(VMX.read_text(encoding="utf8"))
            if not all(cfg.get(k.lower()) == v for k, v in CHANGES.items()):
                return None
            self.folder.mkdir(exist_ok=True, parents=True)
            result = save_index(g)
            result["console"] = current_console()
            write(self.folder / "loaded.json", result)
        except (
            OSError,
            RuntimeError,
            ValueError,
            KeyError,
            IndexError,
            subprocess.SubprocessError,
        ) as exc:
            print("未能更新内核符号，保留已有记录", type(exc).__name__, flush=True)
            return None
        for raw in self.folder.glob("*.txt"):
            path = raw.with_suffix(".json")
            try:
                if not path.is_file():
                    continue
                item = json.loads(path.read_bytes())
                meta = item["console"]
                if item.get("detached") and meta.get("boot_time") and "slide" in meta:
                    decode(path)
            except (OSError, ValueError, KeyError, IndexError) as exc:
                print("原始采样保留，未标注符号", path.name, type(exc).__name__, flush=True)
        return result

    def poll(self):
        if time.monotonic() - self.started < 45 or not (VM / SERIAL).is_file():
            return
        boot = None
        try:
            cfg = settings(VMX.read_text(encoding="utf8"))
            if not all(cfg.get(k.lower()) == v for k, v in CHANGES.items()):
                return
            info = current_console()
            boot = info.get("efi")
            if not boot or boot == self.previous:
                return
            now = time.monotonic()
            state = self.tracked.setdefault(boot, {"records": [], "phases": set(), "ports": -1})
            if len(state["records"]) >= 3 or state.get("failed"):
                return
            # 新阶段和不同 SATA 端口才算推进。同一端口再次复位、同一条日志刷屏不延后诊断。
            phases = set(info.get("offsets", {}))
            ports = info.get("sata_ports", 0)
            if phases - state["phases"] or ports > state["ports"]:
                state["phases"].update(phases)
                state["ports"] = max(ports, state["ports"])
                state["progress"] = now
                return
            if state["records"] and now - state["last"] < 12:
                return
            grace = 105 if {"root", "graphics", "catalog"} & state["phases"] else 45
            if now - state["progress"] < grace:
                return
            state["last"] = now
            path = sample(self.folder)
            state["records"].append(path.name)
            describe(path)
        except (OSError, ValueError, subprocess.SubprocessError, KeyError, IndexError) as exc:
            if boot in self.tracked:
                self.tracked[boot]["failed"] = True
            if isinstance(exc, subprocess.TimeoutExpired):
                command = (
                    exc.cmd[0] if isinstance(exc.cmd, (list, tuple)) and exc.cmd else "unknown"
                )
                try:
                    self.folder.mkdir(parents=True, exist_ok=True)
                    write(
                        self.folder / f"timeout-{time.time_ns()}.json",
                        {
                            "efi": boot,
                            "program": Path(command).name,
                            "seconds": exc.timeout,
                        },
                    )
                except OSError:
                    pass
            print("调试通道暂不可用，原连接任务继续", type(exc).__name__, flush=True)


def main():
    from datetime import datetime

    from tahoe_cua import connection
    from tahoe_probe import preflight
    from tahoe_ssh import session

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "action",
        choices=(
            "guest-on",
            "guest-off",
            "host-on",
            "host-off",
            "status",
            "index",
            "sample",
            "resolve",
        ),
    )
    parser.add_argument("--count", type=int, choices=range(1, 6), default=1)
    parser.add_argument("--record", type=Path)
    args = parser.parse_args()
    if args.action == "status":
        print(json.dumps({"vmx": endpoint(), "console": current_console()}, indent=2))
    elif args.action == "sample":
        folder = BACKUP / datetime.now().strftime("capture-%Y%m%d-%H%M%S-%f")
        for i in range(args.count):
            if i:
                time.sleep(1)
            describe(sample(folder))
    elif args.action == "resolve":
        check(args.record is not None and args.record.is_file(), "请指定 --record 指向采样 JSON")
        describe(args.record)
    elif args.action in ("host-on", "host-off"):
        with exclusive():
            print(change_vmx(args.action == "host-off"))
    else:
        user, key = connection()
        import getpass

        login = getpass.getpass("Tahoe local account: ")
        with exclusive(), session(preflight(require_media=False), user, key, login=login) as ssh:
            g = Guest(ssh, login)
            print(
                save_index(g)
                if args.action == "index"
                else change_boot(g, args.action == "guest-off")
            )


if __name__ == "__main__":
    main()
