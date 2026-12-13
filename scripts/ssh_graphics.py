"""用 SSH 的双向标准流连接 macOS 客体原生进程和 Windows Reims 宿主。"""

import hashlib
import json
import os
import plistlib
import re
import secrets
import shlex
import statistics
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from datetime import datetime
from pathlib import Path

from client_test import HOST
from display_test import validate_capture
from guest_iso import verify_macho
from prepare_tahoe import CACHE, ROOT, check, digest
from stream_test import write_test
from tahoe_probe import preflight
from tahoe_ssh import command

BIN = ROOT / "target/ssh-guest/x86_64-apple-darwin/release"


@contextmanager
def deploy(ssh, sftp):
    base = command(ssh, ["/usr/bin/mktemp", "-d", "/private/tmp/vgpu-XXXXXXXX"]).decode().strip()
    check(re.fullmatch(r"/private/tmp/vgpu-[A-Za-z0-9]{8}", base), "临时工作目录异常")
    files = [base + "/input.bgra", base + "/session.txt"]
    hashes = {}
    try:
        for name in ("vgpu-guest", "buffer-guest", "queue-guest"):
            local = BIN / name
            verify_macho(local.read_bytes())
            remote = base + "/" + name
            files.append(remote)
            sftp.put(str(local), remote)
            hashes[name] = digest(local)
            check(
                command(ssh, ["/usr/bin/shasum", "-a", "256", remote]).decode().split()[0]
                == hashes[name],
                "客体二进制校验失败",
            )
            sftp.chmod(remote, 0o700)
        yield base, hashes
    finally:
        for f in files:
            try:
                sftp.remove(f)
            except FileNotFoundError:
                pass
        for sub in ("frames", "stream"):
            try:
                for n in sftp.listdir(base + "/" + sub):
                    if re.fullmatch(r"frame-[0-9]+\.bgra|display\.bmp", n):
                        sftp.remove(base + "/" + sub + "/" + n)
                sftp.rmdir(base + "/" + sub)
            except FileNotFoundError:
                pass
        sftp.rmdir(base)


def aqua_check(ssh, sftp, base):
    # 使用同一个已核验的 Mach-O，在登录用户的图形会话中检查设备并解码回传图像。
    app = base + "/Verify.app"
    contents = app + "/Contents"
    mac = contents + "/MacOS"
    added = []
    info = {
        "CFBundleExecutable": "vgpu-guest",
        "CFBundleIdentifier": "local.vmware-vgpu.verify",
        "CFBundleName": "VMware vGPU Verify",
        "CFBundleVersion": "1",
        "CFBundlePackageType": "APPL",
        "LSUIElement": True,
        "LSMultipleInstancesProhibited": False,
    }
    try:
        for d in (app, contents, mac):
            sftp.mkdir(d, 0o700)
            added.append(d)
        with sftp.open(contents + "/Info.plist", "wb") as f:
            f.write(plistlib.dumps(info))
        command(ssh, ["/bin/ln", base + "/vgpu-guest", mac + "/vgpu-guest"])
        command(ssh, ["/usr/bin/open", "-g", "-j", "-n", "-W", app, "--args", "--session-check"])
        with sftp.open(base + "/session.txt", "rb") as f:
            lines = f.read(4096).decode().splitlines()
        check(
            len(lines) == 3 and lines[0] == "Aqua" and lines[2] == "AppKit 384x256",
            f"未能在 Aqua 会话核验预览 {lines}",
        )
        print("图形会话", lines, flush=True)
        return {"manager": lines[0], "metal": lines[1], "preview": lines[2]}
    finally:
        for name in (mac + "/vgpu-guest", contents + "/Info.plist"):
            try:
                sftp.remove(name)
            except FileNotFoundError:
                pass
        for d in reversed(added):
            sftp.rmdir(d)


def exchange(
    ssh,
    folder,
    exe,
    args,
    capture=False,
    *,
    mode="--stdio",
    seed=None,
    reply=None,
    requests=None,
    on_line=None,
):
    folder.mkdir()
    if seed is None:
        seed = secrets.randbelow(127) + 1
    check(1 <= seed <= 127, "无效的测试种子")
    sent = hashlib.sha256()
    env = os.environ.copy()
    env.pop("VGPU_CAPTURE_DIR", None)
    if capture:
        env["VGPU_CAPTURE_DIR"] = str(folder)
    with (
        (folder / "host.log").open("xb") as log,
        subprocess.Popen(
            [HOST, str(seed), "--stdio"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=log,
            env=env,
        ) as host,
    ):
        chan = ssh.get_transport().open_session(timeout=10)
        chan.settimeout(45)

        def guest_to_host():
            n = 0
            try:
                while chunk := chan.recv(65536):
                    sent.update(chunk)
                    if requests is not None:
                        check(len(requests) + len(chunk) <= 32 * 1024 * 1024, "请求记录超过上限")
                        requests.extend(chunk)
                    host.stdin.write(chunk)
                    host.stdin.flush()
                    n += len(chunk)
            finally:
                host.stdin.close()
            return n

        def host_to_guest():
            n = 0
            while chunk := host.stdout.read1(65536):
                chan.sendall(chunk)
                if reply is not None:
                    reply.extend(chunk)
                n += len(chunk)
            # 宿主拒绝一条命令后也要让客体读到 EOF，避免双方一直等待下一条响应。
            if not chan.closed:
                chan.shutdown_write()
            return n

        def diagnostics():
            with (folder / "client.log").open("xb") as err:
                pending = b""
                while chunk := chan.recv_stderr(32768):
                    err.write(chunk)
                    if on_line:
                        *lines, pending = (pending + chunk).split(b"\n")
                        for line in lines:
                            on_line(line)

        start = time.monotonic()
        with ThreadPoolExecutor(max_workers=3) as pool:
            try:
                chan.exec_command(shlex.join([exe, mode, *args]))
                up = pool.submit(guest_to_host)
                down = pool.submit(host_to_guest)
                err = pool.submit(diagnostics)
                host_rc = host.wait(timeout=100)
                up_bytes = up.result(timeout=10)
                down_bytes = down.result(timeout=10)
                err.result(timeout=10)
                deadline = time.monotonic() + 6
                while not chan.exit_status_ready() and time.monotonic() < deadline:
                    time.sleep(0.02)
                check(chan.exit_status_ready(), "缺少客体退出状态")
                guest_rc = chan.recv_exit_status()
                elapsed = time.monotonic() - start
                check(
                    host_rc == guest_rc == 0,
                    f"客体退出 {guest_rc}，宿主退出 {host_rc}，见 {folder}",
                )
            finally:
                chan.close()
                if host.poll() is None:
                    host.kill()
    text = (folder / "client.log").read_text(encoding="utf8", errors="replace")
    check("RGFXPASS" in text, "缺少客体确认")
    print(folder.name, "RGFXPASS", up_bytes, down_bytes, round(elapsed, 3), flush=True)
    return {
        "seed": seed,
        "guest_to_host": up_bytes,
        "guest_to_host_sha256": sent.hexdigest(),
        "host_to_guest": down_bytes,
        "elapsed_sec": round(elapsed, 5),
        "client_log_sha256": digest(folder / "client.log"),
        "host_log_sha256": digest(folder / "host.log"),
    }


def display_facts(ssh):
    cards = json.loads(command(ssh, ["/usr/sbin/system_profiler", "SPDisplaysDataType", "-json"]))
    fields = (
        "_name",
        "sppci_model",
        "spdisplays_metal",
        "spdisplays_metalFamily",
        "spdisplays_vendor",
        "spdisplays_vram",
        "spdisplays_device-id",
        "spdisplays_bus",
    )
    devices = [{k: c[k] for k in fields if k in c} for c in cards.get("SPDisplaysDataType", [])]
    classes = {}
    for cls in ("IOFramebuffer", "IOAccelerator", "IOGPU"):
        text = command(ssh, ["/usr/sbin/ioreg", "-r", "-c", cls, "-d", "1"]).decode(
            errors="replace"
        )
        classes[cls] = re.findall(r"<class ([\w.]+), id ", text)

    def number(value):
        return int.from_bytes(value[:4], "little") if isinstance(value, bytes) else int(value)

    nodes = plistlib.loads(
        command(ssh, ["/usr/sbin/ioreg", "-a", "-r", "-c", "IOPCIDevice", "-d", "1"])
    )
    check(len(nodes) > 0, "无法核对 PCI 设备")
    info = plistlib.loads((ROOT / "reims-vgpu/guest/kext/src/Info.plist").read_bytes())
    targets = {
        p["IOPCIPrimaryMatch"]
        for p in info["IOKitPersonalities"].values()
        if p.get("IOClass") == "ReimsGraphics" and p.get("IOProviderClass") == "IOPCIDevice"
    }
    (match,) = targets
    ident = int(match, 16)
    required = f"{ident & 0xFFFF:04x}:{ident >> 16:04x}"
    pci = []
    for item in nodes:
        vendor = number(item.get("vendor-id", 0))
        dev = number(item.get("device-id", 0))
        klass = number(item.get("class-code", 0))
        pci_id = f"{vendor:04x}:{dev:04x}"
        if klass >> 16 == 3 or pci_id == required:
            pci.append({"id": pci_id, "class_code": f"{klass:06x}"})
    return {
        "displays": devices,
        "classes": classes,
        "display_pci": pci,
        "pci_nodes_checked": len(nodes),
        "upstream_device": required,
        "matching_pci_device": any(d["id"] == required for d in pci),
    }


def check_mapped(log, ranges):
    text = log.read_text(encoding="utf8")
    processes = re.findall(r"^REIMS_PROCESSES device=(\d+) client=(\d+)$", text, re.MULTILINE)
    check(len(processes) == 1 and processes[0][0] != processes[0][1], "缺少独立应用和设备进程")

    def count_bytes(capacity, lengths):
        total = 0
        for length in lengths:
            left = capacity - total % capacity
            total += length + (left if left < length else 0)
        return total

    commands = [104, 896, 896, 896] + [696 if r[2] else 568 for r in ranges]
    total = len(commands)
    submitted = count_bytes(32768, commands)
    completed = count_bytes(16384, [24, 48] * total)
    marker = (
        f"REIMS_DEVICE commands={total} submit_bytes={submitted} "
        f"complete_bytes={completed} queues_left=0"
    )
    check(text.splitlines().count(marker) == 1, "环计数或队列清理不符")
    return {
        "processes": 2,
        "commands": total,
        "submit_bytes": submitted,
        "complete_bytes": completed,
        "submit_wraps": submitted // 32768,
        "complete_wraps": completed // 16384,
        "queues_left": 0,
    }


def graphics(ssh, sftp, folder, base, generated):
    sub = folder / ("stream" if generated else "display")
    remote = base + ("/stream" if generated else "/frames")
    args = ["--capture", remote]
    ranges = [(0, 0, 128, 128), (39, 51, 37, 23), (0, 0, 0, 0)]
    if generated:
        path = folder / "input.bgra"
        ranges = write_test(path)
        sftp.put(str(path), base + "/input.bgra")
        check(
            command(ssh, ["/usr/bin/shasum", "-a", "256", base + "/input.bgra"]).decode().split()[0]
            == digest(path),
            "客体长序列输入不同",
        )
        args.append(base + "/input.bgra")
    stats = exchange(ssh, sub, base + "/vgpu-guest", args, True, mode="--mapped")
    stats["device"] = check_mapped(sub / "client.log", ranges)
    if generated:
        path.rename(sub / "source.bgra")
    received = sub / "received"
    received.mkdir()
    for name in [f"frame-{s}.bgra" for s in range(2, 5 + len(ranges))] + ["display.bmp"]:
        sftp.get(remote + "/" + name, str(received / name))
    pixels = validate_capture(sub, stats["seed"], ranges, generated)
    check(
        stats["host_to_guest"]
        == 80 * (pixels["frames"] + 1) + 1 + pixels["pixel_bytes"] + pixels["rect_bytes"],
        "回传字节数与协议不符",
    )
    return {"transport": stats, "pixels": pixels}


def exercise(ssh, cfg, facts):
    folder = CACHE / datetime.now().strftime("tahoe-ssh-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    check(cfg["peer"] == ssh.get_transport().getpeername()[0], "测试机地址不符")
    report = {
        "mode": "macOS Reims Device shared queue (display and stream), SSH stdio to Windows Reims",
        "guest": facts,
        "host_sha256": digest(HOST),
        "started": datetime.now().astimezone().isoformat(),
    }
    report["revision"] = subprocess.check_output(
        ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
    ).strip()
    report["clean_checkout"] = not subprocess.check_output(
        ["git", "status", "--porcelain"], cwd=ROOT
    ).strip()
    report["reims_revision"] = subprocess.check_output(
        ["git", "rev-parse", "HEAD"], cwd=ROOT / "reims-vgpu", text=True
    ).strip()
    with ssh.open_sftp() as sftp, deploy(ssh, sftp) as (base, hashes):
        report["guest_hashes"] = hashes
        exe = base + "/vgpu-guest"
        try:
            metal = command(ssh, [exe, "--metal-status"]).decode().strip()
        except RuntimeError as e:
            metal = f"检查失败 {e}"
        print("Metal", metal, flush=True)
        report["native_metal"] = metal
        (folder / "guest.json").write_text(
            json.dumps(report, indent=2, ensure_ascii=False), encoding="utf8"
        )
        report["graphics_inventory"] = display_facts(ssh)
        print(report["graphics_inventory"], flush=True)
        report["display"] = graphics(ssh, sftp, folder, base, False)
        (folder / "display.json").write_text(
            json.dumps(report, indent=2, ensure_ascii=False), encoding="utf8"
        )
        report["buffers"] = exchange(ssh, folder / "buffers", base + "/buffer-guest", [])
        stats = (folder / "buffers/host.log").read_text(encoding="utf8", errors="replace")
        check(
            "RGFX05 created=65 slots=2 submits=192 upload=68928 readback=8454144" in stats,
            "缓冲读回计数不符",
        )
        report["buffers"].update(
            created=65, slots=2, submits=192, upload_bytes=68928, readback_bytes=8454144
        )
        for width in (1, 2):
            name = f"queues-{width}"
            rounds = 128 // width
            stats = exchange(ssh, folder / name, base + "/queue-guest", [str(width), str(rounds)])
            text = (folder / name / "host.log").read_text(encoding="utf8", errors="replace")
            check(f"RGFX04 queues={width} rounds={rounds} checked=8388608 " in text, "队列计数不符")
            rows = (folder / name / "client.log").read_text(encoding="utf8").splitlines()
            check(len(rows) == rounds + 1 and rows[-1] == "RGFXPASS", "队列回执数量不符")
            samples = [tuple(map(int, line.split())) for line in rows[:-1]]
            check([r[0] for r in samples] == list(range(1, rounds + 1)), "客体队列序号不符")
            times = [sum(r[i] for r in samples) for i in (2, 3)]
            check(f"gpu_ns={times}" in text, "两端 GPU 时间戳不同")
            stats["rounds"] = rounds
            stats["gpu_ns"] = times
            stats["round_p50_us"] = statistics.median(r[1] for r in samples) / 1000
            report[name] = stats
        with tempfile.TemporaryDirectory(dir=folder) as temp:
            report["stream"] = graphics(ssh, sftp, Path(temp), base, True)
        report["aqua"] = aqua_check(ssh, sftp, base)
    end = preflight(require_media=False)
    check(end == cfg, "测试期间网络、进程或磁盘链变化")
    (folder / "passed.json").write_text(
        json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf8", newline="\n"
    )
    print("Tahoe 跨机验证通过", folder, flush=True)
    return folder
