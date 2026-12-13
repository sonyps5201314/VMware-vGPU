"""由 Launch Services 启动设备测试应用，直接从 VMnet8 收发原生 Metal 协议。"""

import hashlib
import ipaddress
import plistlib
import re
import secrets
import shlex
import socket
import struct
import subprocess
import time

from client_test import HOST
from metal_batch import inspect_requests
from metal_readback import PROFILE_BYTES, compare
from prepare_tahoe import check, digest


def compare_session(reference, candidate, index):
    check(
        reference["pipeline_wire_identifier"] == 1
        and candidate["pipeline_wire_identifier"] == index,
        "后端管线标识与会话顺序不一致",
    )
    check(
        reference["first_pipeline_events_sha256"] == reference["events_without_times_sha256"],
        "首个会话的管线标识校验失败",
    )
    check(
        (reference["events_without_times_sha256"] == candidate["events_without_times_sha256"])
        == (index == 1),
        "后端管线标识没有按会话更新",
    )
    compare(
        reference,
        candidate | {"events_without_times_sha256": candidate["first_pipeline_events_sha256"]},
    )


def captures(data, count):
    check(1 <= count <= 16, "图形服务的会话数无效")
    offset = 0
    for _ in range(count):
        parts = []
        for _ in range(2):
            check(len(data) - offset >= 8, "VMnet 核对数据缺少长度")
            n = struct.unpack_from("<Q", data, offset)[0]
            offset += 8
            check(0 < n <= 32 * 1024 * 1024 and offset + n <= len(data), "VMnet 核对数据长度异常")
            parts.append(data[offset : offset + n])
            offset += n
        check(parts[0].startswith(b"RGFX07\n"), "VMnet 核对数据协议不符")
        yield parts
    check(offset == len(data), "出现额外的图形服务会话")


def unpack_capture(data):
    (parts,) = captures(data, 1)
    return parts


def select_peer(line, cfg):
    match = re.fullmatch(rb"VMNET_READY address=([0-9.]+) port=(\d+) host=([0-9.]+)", line)
    check(match, "VMnet 地址记录格式不符")
    guest, port, host = match[1].decode(), int(match[2]), match[3].decode()
    check(
        guest == cfg["peer"] and host == cfg["host_ip"] and host != guest and 1024 <= port <= 65535,
        "VMnet 连接端点不匹配",
    )
    for addr in (host, guest):
        ip = ipaddress.IPv4Address(addr)
        check(
            ip.is_private and not ip.is_loopback and not ip.is_link_local,
            "只允许本测试机的私有网络",
        )
    return f"{guest}:{port}"


def package(
    ssh,
    sftp,
    root,
    binaries,
    *,
    endpoint=None,
    seed=None,
    native_base=False,
    provider=False,
    offscreen=False,
    stop_after_copies=False,
    hold_after_copies=False,
    long_copies=False,
    publication=0,
    check_limits=False,
    drawable=False,
    framebuffer_only=False,
    drawable_size=None,
    compare_reads=False,
):
    from tahoe_ssh import command

    app = root + f"/Metal-{secrets.token_hex(4)}.app"
    contents = app + "/Contents"
    check(
        not provider or (native_base and endpoint is None and seed),
        "本机服务必须使用无端点配置的 Apple 基类插件",
    )
    check(not native_base or endpoint or provider, "IOGPU 分支只通过加速器端口创建设备")
    plugin = "JKIOGPU" if native_base else "JKWindow"
    executable = "port-app" if endpoint or provider else "metal-queue"
    info = {
        "CFBundleExecutable": executable,
        "CFBundleIdentifier": "local.jk.PortTest"
        if endpoint or provider
        else "local.jk.WindowTest",
        "CFBundleName": "JK Window Test",
        "CFBundleVersion": "1.0.0",
        "CFBundlePackageType": "APPL",
        "TestIOGPU": native_base,
        "TestOffscreen": offscreen,
        "LSUIElement": True,
        "LSMultipleInstancesProhibited": False,
    }
    for part in (
        "",
        "/Contents",
        "/Contents/MacOS",
        "/Contents/PlugIns",
        f"/Contents/PlugIns/{plugin}.bundle",
        f"/Contents/PlugIns/{plugin}.bundle/Contents",
        f"/Contents/PlugIns/{plugin}.bundle/Contents/MacOS",
    ):
        sftp.mkdir(app + part, 0o700)
    if provider:
        info["TestSeed"] = seed
    if drawable:
        check(provider and check_limits and not offscreen, "绘制层需要真实图形会话及设备")
        info["TestDrawable"] = True
        info["TestFramebufferOnly"] = framebuffer_only
    if drawable_size:
        w, h = drawable_size
        check(
            drawable
            and 128 < w <= 4096
            and 128 < h <= 4096
            and ((w * 4 + 255) // 256 * 256) * h <= 16 << 20,
            "图层大小不在回读范围内",
        )
        info.update(TestPixelWidth=w, TestPixelHeight=h)
    if compare_reads:
        check(drawable_size and w * h * 4 > 512 * 1024, "对照需要跨块读回")
        info["TestCompareReads"] = True
    if check_limits:
        check(provider and native_base, "设备限制初始化需要 Apple 设备基类")
        info["TestLimits"] = True
    if publication:
        check(provider and publication in (0x4A4B1000, 0x4A4B1001, 0x4A4B1003), "未知的临时发布模式")
        info["TestPublication"] = publication
    if stop_after_copies:
        check(provider and offscreen, "中途退出只用于离屏并发测试")
        info["TestStopAfterCopies"] = True
    if hold_after_copies:
        check(provider and offscreen and not stop_after_copies, "等待继续提交只用于独立队列")
        info["TestHoldAfterCopies"] = True
    if long_copies:
        check(
            provider and offscreen and not stop_after_copies and not hold_after_copies,
            "连续复制需独立使用离屏服务",
        )
        info["TestLongCopies"] = True
    if endpoint:
        info["TestSeed"] = seed
        resources = contents + f"/PlugIns/{plugin}.bundle/Contents/Resources"
        sftp.mkdir(resources, 0o700)
        with sftp.open(resources + "/JKEndpoint.plist", "wx") as f:
            f.write(plistlib.dumps(endpoint))
        with sftp.open(resources + "/JKEndpoint.plist", "rb") as f:
            check(plistlib.loads(f.read(4096)) == endpoint, "插件端点写入后不一致")
    with sftp.open(contents + "/Info.plist", "wx") as f:
        f.write(plistlib.dumps(info))
    for name in (
        executable,
        f"{plugin}.bundle/Contents/Info.plist",
        f"{plugin}.bundle/Contents/MacOS/{plugin}",
    ):
        dest = contents + ("/MacOS/" if name == executable else "/PlugIns/") + name
        command(ssh, ["/bin/ln", root + "/" + name, dest])
        check(
            command(ssh, ["/usr/bin/shasum", "-a", "256", dest]).decode().split()[0]
            == binaries[name],
            "应用打包产物摘要不符",
        )
    return app


def provider_finished(data):
    if re.search(rb"^METAL_ABANDON completed=64 seed=\d+\n", data, re.MULTILINE):
        return True
    return b"METAL_WORK_DONE\n" in data and bool(
        re.search(rb"^METAL_(?:EXIT_CLOSE|AUTOCLOSE) commands=\d+\n", data, re.MULTILINE)
    )


def check_close(log_lines, reply, native_base):
    check(
        log_lines.count(b"METAL_WORK_DONE" if native_base else b"RGFXPASS") == 1, "桌面应用没有完成"
    )
    if native_base:
        positions = [
            i
            for i, line in enumerate(log_lines)
            if line.startswith((b"METAL_AUTOCLOSE ", b"METAL_EXIT_CLOSE "))
        ]
        check(len(positions) == 1 and reply.endswith(b"RGFXPASS\n"), "IOGPU 会话未正常完成并关闭")
        if log_lines[positions[0]].startswith(b"METAL_EXIT_CLOSE "):
            check(positions[0] > log_lines.index(b"METAL_WORK_DONE"), "IOGPU 会话在应用结束前退出")


def execute(
    ssh,
    sftp,
    cfg,
    exe,
    binaries,
    folder,
    mode,
    seed,
    on_line,
    *,
    port_entry=None,
    native_base=False,
):
    check(mode in ("iokit", "accelerator"), "直接连接要求驱动映射")
    folder.mkdir()
    setup = None
    if port_entry is not None:
        check(port_entry > 0 and mode == "accelerator", "端口应用要求真实加速器")
        setup = {
            "GuestAddress": cfg["peer"],
            "HostAddress": cfg["host_ip"],
            "RegistryID": port_entry,
        }
    app = package(
        ssh,
        sftp,
        exe.rsplit("/", 1)[0],
        binaries,
        endpoint=setup,
        seed=seed,
        native_base=native_base,
    )
    log = app + ".log"
    with sftp.open(log, "wx"):
        pass
    args = [
        "/usr/bin/open",
        "-n",
        "-g",
        "-W",
        "--stderr",
        log,
        app,
    ]
    if not setup:
        args.extend(["--args", "--direct-" + mode, cfg["peer"], cfg["host_ip"]])
    start = time.monotonic()
    source, output, error = ssh.exec_command(shlex.join(args), timeout=110)
    source.close()
    proc = None
    endpoint = None
    pending = b""
    app_pid = None
    with (folder / "client.log").open("xb") as record, (folder / "host.log").open("xb") as diag:
        try:
            with sftp.open(log, "rb", bufsize=0) as stream:
                while True:
                    check(time.monotonic() - start < 100, "等待桌面应用超时")
                    buf = stream.read(16384)
                    if buf:
                        record.write(buf)
                        record.flush()
                        *lines, pending = (pending + buf).split(b"\n")
                        for line in lines:
                            if line.startswith(b"METAL_APP "):
                                item = re.fullmatch(rb"METAL_APP pid=([0-9]+) detached=1", line)
                                check(item and app_pid is None, "独立应用进程信息异常")
                                app_pid = int(item[1])
                            if line.startswith(b"VMNET_READY "):
                                check(proc is None and app_pid, "重复监听或应用未就绪")
                                endpoint = select_peer(line, cfg)
                                proc = subprocess.Popen(
                                    [HOST, str(seed), "--vmnet-queue", cfg["host_ip"], endpoint],
                                    stdin=subprocess.DEVNULL,
                                    stdout=subprocess.PIPE,
                                    stderr=diag,
                                )
                            if on_line:
                                on_line(line)
                        continue
                    if output.channel.exit_status_ready():
                        break
                    if proc and proc.poll() not in (None, 0):
                        raise RuntimeError(f"Windows 后端提前退出，见 {folder}")
                    time.sleep(0.035)
            rc = output.channel.recv_exit_status()
            check(rc == 0, f"启动桌面应用失败 {error.read(512).decode(errors='replace')}")
            check(proc is not None, "应用未启动 GPU 连接")
            data, _ = proc.communicate(timeout=20)
            check(proc.returncode == 0, "VMnet 后端失败")
            up, reply = unpack_capture(data)
        finally:
            output.channel.close()
            if proc and proc.poll() is None:
                proc.kill()
                proc.wait(timeout=10)
    elapsed = round(time.monotonic() - start, 5)
    check_close((folder / "client.log").read_bytes().splitlines(), reply, native_base)
    expected = f"VMNET_QUEUE local={cfg['host_ip']} peer={endpoint}"
    check(
        (folder / "host.log").read_bytes().splitlines().count(expected.encode()) == 1,
        "宿主地址回证不符",
    )
    return {
        "seed": seed,
        "guest_to_host": len(up),
        "guest_to_host_sha256": hashlib.sha256(up).hexdigest(),
        "batch": inspect_requests(up),
        "host_to_guest": len(reply),
        "elapsed_sec": elapsed,
        "client_log_sha256": digest(folder / "client.log"),
        "host_log_sha256": digest(folder / "host.log"),
        "app_pid": app_pid,
        "port_entry": port_entry,
        "native_base": native_base,
        "mode": mode,
        "standalone": True,
        "transport": "VMnet8 TCP",
    }, reply


def check_declines(ssh, sftp, cfg, exe, binaries, entry):
    root = exe.rsplit("/", 1)[0]
    results = {}
    for kind in ("missing", "stale", "disconnect", "short", "invalid"):
        endpoint = {
            "GuestAddress": cfg["peer"],
            "HostAddress": cfg["host_ip"],
            "RegistryID": entry + int(kind == "stale"),
        }
        if kind == "missing":
            bundle = root + "/JKWindow.bundle"
        else:
            app = package(ssh, sftp, root, binaries, endpoint=endpoint, seed=17)
            bundle = app + "/Contents/PlugIns/JKWindow.bundle"
        source, out, err = ssh.exec_command(
            shlex.join([root + "/port-app", "--expect-decline", bundle]), timeout=40
        )
        source.close()
        connected = False
        opened = False
        declined = False
        try:
            for line in err:
                line = line.strip()
                if line.startswith("METAL_ACCELERATOR "):
                    opened = f"entry={entry} " in line
                if line.startswith("VMNET_READY "):
                    check(
                        kind not in ("missing", "stale") and not connected,
                        "缺失或过期端点不应开启连接",
                    )
                    target = select_peer(line.encode(), cfg)
                    with socket.create_connection(
                        (cfg["peer"], int(target.rsplit(":", 1)[1])),
                        timeout=5,
                        source_address=(cfg["host_ip"], 0),
                    ) as conn:
                        connected = True
                        with conn.makefile("rb") as stream:
                            check(stream.read(7) == b"RGFX07\n", "握手类型异常")
                            if kind != "disconnect":
                                conn.sendall(b"\x11")
                                check(
                                    stream.read(8) == struct.pack("<II", 7, 0), "预期请求设备能力"
                                )
                                conn.sendall(bytes(19 if kind == "short" else PROFILE_BYTES))
                if line == f"METAL_DECLINE entry={entry}":
                    declined = True
            rc = out.channel.recv_exit_status()
            check(
                rc == 0 and opened and declined and connected == (kind not in ("missing", "stale")),
                f"端口初始化未按预期返回 nil，场景 {kind} 退出码 {rc}",
            )
            results[kind] = {"entry": entry, "connected": connected, "nil": declined, "exit": rc}
        finally:
            out.channel.close()
    return results
