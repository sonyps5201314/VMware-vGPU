"""在指定 Tahoe 测试机上构建、核对、按需安装并验收项目驱动。系统审批走系统设置。"""

import argparse
import getpass
import hashlib
import json
import plistlib
import re
import shlex
import stat
import subprocess
import sys
import time
from contextlib import contextmanager, nullcontext
from datetime import datetime

import paramiko
from driver_state import attached_node, decide, identity, load_result, validate_window
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_probe import preflight
from tahoe_ssh import command, guest_info, session

KERNEL = ROOT / "guest-macos/kernel"
BASE = CACHE / "tahoe-driver"
PROBE = "JKLoadProbe"
PROBE_ID = "local.jk.JKLoadProbe"
BRIDGE = "JKVgpuBridge"
ACCELERATOR = "JKVgpuAccelerator"
METAL = "JKVgpuMetal"
CATALOG = "JKVgpuCatalog"
PROBE_EVIDENCE = ROOT / "evidence/2026-12-13/kext-probe/variant-builds.json"
AUX = "/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
TRANSIENT = {
    "awaiting_approval",
    "awaiting_restart",
    "load_requested",
    "not_in_collection",
    "old_driver_running",
}


def write(path, data):
    temp = path.with_suffix(".tmp")
    temp.write_text(
        json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf8", newline="\n"
    )
    temp.replace(path)


@contextmanager
def exclusive():
    import msvcrt

    BASE.mkdir(exist_ok=True)
    with (BASE / "driver.lock").open("a+b") as lock:
        lock.seek(0)
        try:
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as exc:
            raise RuntimeError("另一个驱动任务正在运行，未重复提交") from exc
        try:
            yield
        finally:
            lock.seek(0)
            msvcrt.locking(lock.fileno(), msvcrt.LK_UNLCK, 1)


def probe_sources(*, extra_log=False):
    sys.path.insert(0, str(KERNEL / PROBE))
    try:
        from variants import approval_probe, variants

        return approval_probe() if extra_log else dict(variants())["version-only"]
    finally:
        sys.path.pop(0)


def driver_config(kind):
    if kind == "catalog":
        from tahoe_metal import REV, UPSTREAM

        src = KERNEL / CATALOG
        files = {
            key: (src / key).read_bytes().replace(b"\r\n", b"\n")
            for key in (
                "Makefile",
                "Catalog.cpp",
                "Catalog.h",
                "Module.c",
                "Info.plist",
                "Pipe.hpp",
                "PostGamma.hpp",
                "PipeCheck.cpp",
                "Surface.hpp",
                "DeviceControl.hpp",
                "DisplayOutput.hpp",
                "BootChannel.hpp",
                "BootOwner.hpp",
            )
        }
        for key in (
            "RgfxPipeNotifications.hpp",
            "RgfxPipeTransactions.hpp",
            "RgfxSurfacePlace.hpp",
            "RgfxPipeColor.hpp",
            "AppleGraphicsDeviceControl.hpp",
            "RgfxAgdcDisplays.hpp",
            "RgfxIOGPUReplies.hpp",
        ):
            files[key] = subprocess.check_output(
                ["git", "show", f"{REV}:guest/kext/src/{key}"], cwd=UPSTREAM
            )
        files["reims_graphics_wire.h"] = subprocess.check_output(
            ["git", "show", f"{REV}:crates/reims-vgpu-graphics/include/reims_graphics_wire.h"],
            cwd=UPSTREAM,
        )
        for parent, key in ((METAL, "MetalNode.h"), (METAL, "Query.hpp"), (BRIDGE, "Window.h")):
            files[key] = (KERNEL / parent / key).read_bytes().replace(b"\r\n", b"\n")
        return (
            CATALOG,
            "local.jk.JKVgpuCatalog",
            files,
            json.loads((src / "build.json").read_bytes()),
            "JKVgpuCatalog ABI 1 ready",
        )
    if kind == "metal":
        from tahoe_metal import REV, UPSTREAM
        from tahoe_port import iogpu_type

        src = KERNEL / METAL
        files = {
            key: (src / key).read_bytes().replace(b"\r\n", b"\n")
            for key in (
                "Makefile",
                "Metal.cpp",
                "Query.hpp",
                "MetalNode.h",
                "QueryCheck.cpp",
                "Module.c",
                "Info.plist",
            )
        }
        files["Window.h"] = (KERNEL / BRIDGE / "Window.h").read_bytes().replace(b"\r\n", b"\n")
        files["Accelerator.h"] = (
            (KERNEL / ACCELERATOR / "Accelerator.h").read_bytes().replace(b"\r\n", b"\n")
        )
        files["RgfxIOGPUReplies.hpp"] = subprocess.check_output(
            ["git", "show", REV + ":guest/kext/src/RgfxIOGPUReplies.hpp"], cwd=UPSTREAM
        )
        check(
            f"#define JK_METAL_DEVICE_TYPE {iogpu_type()}u".encode() in files["MetalNode.h"],
            "驱动与上游的设备客户端类型不同",
        )
        return (
            METAL,
            "local.jk.JKVgpuMetal",
            files,
            json.loads((src / "build.json").read_bytes()),
            "JKVgpuMetal ABI 1 attached",
        )
    if kind == "accelerator":
        src = KERNEL / ACCELERATOR
        files = {
            key: (src / key).read_bytes().replace(b"\r\n", b"\n")
            for key in ("Makefile", "Accelerator.cpp", "Accelerator.h", "Info.plist", "Module.c")
        }
        files["Window.h"] = (KERNEL / BRIDGE / "Window.h").read_bytes().replace(b"\r\n", b"\n")
        return (
            ACCELERATOR,
            "local.jk.JKVgpuAccelerator",
            files,
            json.loads((src / "build.json").read_bytes()),
            "JKVgpuAccelerator ABI 1 attached",
        )
    if kind == "probe-log":
        evidence = PROBE_EVIDENCE.with_name("cua-approval.json")
        return (
            PROBE,
            PROBE_ID,
            probe_sources(extra_log=True),
            json.loads(evidence.read_bytes())["target"],
            "JKLoadProbe CUA approval check 20261213",
        )
    if kind == "probe":
        target = {"version": "1.0.1", **json.loads(PROBE_EVIDENCE.read_bytes())["version-only"]}
        return PROBE, PROBE_ID, probe_sources(), target, "JKLoadProbe revision 2 ready"
    check(kind == "bridge", "未知驱动")
    src = KERNEL / BRIDGE
    files = {
        k: (src / k).read_bytes().replace(b"\r\n", b"\n")
        for k in (
            "Makefile",
            "Bridge.cpp",
            "Module.c",
            "Info.plist",
            "Window.h",
            "MappedWindow.h",
            "WindowCheck.cpp",
            "WindowGPU.cpp",
        )
    }
    files["reims_graphics_wire.h"] = (
        ROOT / "reims-vgpu/crates/reims-vgpu-graphics/include/reims_graphics_wire.h"
    ).read_bytes()
    return (
        BRIDGE,
        "local.jk.JKVgpuBridge",
        files,
        json.loads((src / "build.json").read_bytes()),
        "JKVgpuBridge ABI 1 ready",
    )


def test_window(guest, sftp, folder, exe, mode):
    import ssh_graphics

    run = folder / mode
    local = folder / "window-check"
    sftp.get(exe, str(local))
    check(
        digest(local) == guest.read("/usr/bin/shasum", "-a", "256", exe).split()[0],
        "窗口客户端摘要变化",
    )
    info = ssh_graphics.exchange(
        guest.ssh, run, exe, [], mode="--gpu" if mode == "iokit" else "--ram-control"
    )
    info.update(
        validate_window(
            mode,
            (run / "client.log").read_text(encoding="utf8"),
            (run / "host.log").read_text(encoding="utf8", errors="replace"),
        )
    )
    info["executable_sha256"] = digest(local)
    return info


def sha(data):
    return hashlib.sha256(data).hexdigest()


@contextmanager
def staging(ssh, sftp):
    base = (
        command(ssh, ["/usr/bin/mktemp", "-d", "/private/tmp/vgpu-build-XXXXXXXX"]).decode().strip()
    )
    check(re.fullmatch(r"/private/tmp/vgpu-build-[a-zA-Z0-9]{8}", base), "创建目录失败")

    def clear(path):
        check(stat.S_ISDIR(sftp.lstat(path).st_mode), "临时目录类型变化")
        for item in sftp.listdir_attr(path):
            check("/" not in item.filename and item.filename not in (".", ".."), "文件名异常")
            name = path + "/" + item.filename
            if stat.S_ISDIR(item.st_mode):
                clear(name)
            else:
                sftp.remove(name)
        sftp.rmdir(path)

    try:
        yield base
    finally:
        clear(base)


class Guest:
    def __init__(self, ssh, login):
        self.ssh = ssh
        self.login = login

    def execute(self, args, *, admin=False, allow_failure=False, timeout=90):
        cmd = shlex.join(args)
        if admin:
            status, output, error = self.execute(
                ["/usr/bin/sudo", "-n", "--", *args], allow_failure=True, timeout=timeout
            )
            # 仅在 sudo 明确要求密码、目标命令尚未运行时才认证。其他失败不能重放安装操作。
            if not (
                self.login
                and status == 1
                and not output
                and error.strip() == "sudo: a password is required"
            ):
                if status and not allow_failure:
                    raise RuntimeError(f"{args[0]} 退出 {status}，{error[:400]}")
                return status, output, error
            cmd = "/usr/bin/sudo -k -S -p '' -- " + cmd
        source, out, err = self.ssh.exec_command(cmd, timeout=timeout)
        if admin:
            source.write(self.login + "\n")
            source.flush()
        source.close()
        text = out.read().decode(errors="replace")
        error = err.read().decode(errors="replace")
        code = out.channel.recv_exit_status()
        if code == -1 and not allow_failure:
            raise ConnectionError(f"{args[0]} 未收到远端退出状态")
        if code and not allow_failure:
            raise RuntimeError(f"{args[0]} 退出 {code}，{error[:400]}")
        return code, text, error

    def read(self, *args, admin=False):
        return self.execute(args, admin=admin)[1].strip()

    def boot(self):
        return self.read("/usr/sbin/sysctl", "-n", "kern.bootsessionuuid")

    def package(self, sftp, path, name, bundle, *, installed):
        members = ["Contents/Info.plist", f"Contents/MacOS/{name}"]
        try:
            sftp.lstat(path)
        except FileNotFoundError:
            return None
        for rel in ("", "/Contents", "/Contents/MacOS", *("/" + m for m in members)):
            attr = sftp.lstat(path + rel)
            kind = stat.S_ISREG if rel.lstrip("/") in members else stat.S_ISDIR
            check(kind(attr.st_mode), "扩展路径包含非预期文件类型")
            if installed:
                check(
                    attr.st_uid == 0 and attr.st_gid == 0 and not attr.st_mode & 0o022,
                    "已安装文件权限有误",
                )
        for sub, entries in [
            ("", {"Contents"}),
            ("/Contents", {"MacOS", "Info.plist"}),
            ("/Contents/MacOS", {name}),
        ]:
            check(set(sftp.listdir(path + sub)) == entries, "扩展包内存在其他文件，停止操作")
        with sftp.open(path + "/" + members[0], "rb") as src:
            plist = plistlib.loads(src.read(65536))
        check(
            plist["CFBundleIdentifier"] == bundle
            and plist["CFBundleExecutable"] == name
            and plist["CFBundlePackageType"] == "KEXT",
            "包标识或类型不符",
        )
        ident = self.read("/usr/bin/xcrun", "dwarfdump", "--uuid", path + "/" + members[1])
        result = re.fullmatch(r"UUID: ([0-9A-F-]{36}) \(x86_64\) .+", ident)
        check(result is not None, "目标架构或 UUID 异常")
        hashes = {
            key: self.read("/usr/bin/shasum", "-a", "256", path + "/" + key).split()[0]
            for key in members
        }
        return {"version": plist["CFBundleVersion"], "uuid": result[1], "sha256": hashes}

    def observe(self, sftp, name, bundle, target):
        boot = self.boot()
        disk = self.package(sftp, f"/Library/Extensions/{name}.kext", name, bundle, installed=True)
        if disk and disk["uuid"] == target["uuid"]:
            check(disk == target, "同 UUID 的安装内容已变化")
        rows = self.read("/usr/bin/kmutil", "showloaded", "--list-only")
        kc = self.read(
            "/usr/bin/kmutil",
            "inspect",
            "--auxiliary-path",
            AUX,
            "--show-extension-info",
            "--show-kext-uuids",
            admin=True,
        )
        check(boot and boot == self.boot(), "读取期间发生重启")
        return {
            "boot": boot,
            "disk": disk["uuid"] if disk else None,
            "package": disk,
            "aux": identity(kc, bundle),
            "loaded": identity(rows, bundle),
        }

    def logs(self, name):
        return self.read(
            "/usr/bin/log",
            "show",
            "--last",
            "boot",
            "--style",
            "compact",
            "--info",
            "--predicate",
            f'process == "kernel" AND eventMessage CONTAINS "{name}"',
        ).splitlines()[-12:]

    def registry(self, name):
        def nodes(klass, depth):
            return plistlib.loads(
                command(self.ssh, ["/usr/sbin/ioreg", "-a", "-r", "-c", klass, "-d", str(depth)])
            )

        return attached_node(nodes(BRIDGE, 2), nodes(name, 1), name)


def build(guest, sftp, base, name, bundle, files, folder):
    for key, data in files.items():
        with sftp.open(base + "/" + key, "wx") as remote:
            remote.write(data)
        check(
            guest.read("/usr/bin/shasum", "-a", "256", base + "/" + key).split()[0] == sha(data),
            "传输校验失败",
        )
    rc, stdout, stderr = guest.execute(["/usr/bin/make", "-C", base, "check"], allow_failure=True)
    (folder / "build.log").write_text(stdout + stderr, encoding="utf8")
    check(
        not rc
        and "warning:" not in (stdout + stderr).lower()
        and "error:" not in (stdout + stderr).lower(),
        "编译或检查失败，见 build.log",
    )
    source = base + f"/build/{name}.kext"
    if name == CATALOG:
        check("JK_OUTPUT paired=1 reset=1 bounds=1" in stdout.splitlines(), "显示输出来源或范围检查失败")
        check("JK_BOOT owner=1 window=1 retired=1" in stdout.splitlines(), "启动窗口所有权验证失败")
        check("JK_PIPE sizes=264,280 declined=536" in stdout.splitlines(), "显示管线状态检查未通过")
        check(
            "JK_STREAM size=176 pipeline=6508 selectors=15" in stdout.splitlines(),
            "显示能力检查未通过",
        )
        for symbol in (
            "__ZTV26AppleGraphicsDeviceControl",
            "__ZN26AppleGraphicsDeviceControl10gMetaClassE",
            "__ZN26AppleGraphicsDeviceControl5startEP9IOService",
            "__ZN26AppleGraphicsDeviceControl9terminateEj",
            "__ZN26AppleGraphicsDeviceControl24vendor_doDeviceAttributeEjPmmS0_S0_P17AGDCClientState_t",
        ):
            check(
                any(
                    line.strip().startswith(symbol + " in ")
                    and "com.apple.AppleGraphicsDeviceControl " in line
                    for line in stdout.splitlines()
                ),
                f"图形设备控制依赖未解析 {symbol}",
            )
        check(
            "JK_GAMMA sizes=264,280 linear=6 unorm16=65536" in stdout.splitlines(),
            "显示颜色检查未通过",
        )
        check(
            "JK_COMPLETION sizes=264,280 words=8,11 checked=12" in stdout.splitlines(),
            "显示完成通知检查未通过",
        )
    if name == METAL:
        check(
            "JK_QUERY type=5 accepted=2 declined=222 info=536 config=64 shared=393216"
            in stdout.splitlines(),
            "设备查询单元检查未通过",
        )
    if name in (ACCELERATOR, METAL, CATALOG):
        for symbol in (
            "__ZTV13IOAccelerator",
            "__ZN13IOAccelerator10gMetaClassE",
            "__ZN13IOAcceleratorC2EPK11OSMetaClass",
            "__ZN13IOAcceleratorD2Ev",
        ):
            check(
                any(
                    symbol in line and "com.apple.iokit.IOGraphicsFamily " in line
                    for line in stdout.splitlines()
                ),
                f"未解析加速器依赖 {symbol}",
            )
    spec = guest.package(sftp, source, name, bundle, installed=False)
    check(spec is not None, "构建未生成目标文件")
    for member, h in spec["sha256"].items():
        path = folder / f"{name}.kext" / member
        path.parent.mkdir(exist_ok=True, parents=True)
        sftp.get(source + "/" + member, str(path))
        check(digest(path) == h, "构建产物取回后摘要不符")
    return source, spec


def install(guest, sftp, source, name, bundle, target, observation):
    path = f"/Library/Extensions/{name}.kext"
    check(not observation["loaded"], "仍有旧版在运行，未替换")
    check(guest.package(sftp, source, name, bundle, installed=False) == target, "候选文件已变化")
    current = guest.package(sftp, path, name, bundle, installed=True)
    check(current == observation["package"], "安装目标已变化")
    if not current:
        for sub in ("", "/Contents", "/Contents/MacOS"):
            guest.read("/bin/mkdir", "-m", "755", path + sub, admin=True)
    for sub in (f"Contents/MacOS/{name}", "Contents/Info.plist"):
        mode = "644" if sub.endswith(".plist") else "755"
        guest.read(
            "/usr/bin/install",
            "-m",
            mode,
            "-o",
            "root",
            "-g",
            "wheel",
            source + "/" + sub,
            path + "/" + sub,
            admin=True,
        )
    check(guest.package(sftp, path, name, bundle, installed=True) == target, "安装后校验未通过")


def regression(
    ssh,
    cfg,
    facts,
    folder,
    *,
    iokit,
    display=None,
    accelerator=False,
    standalone=False,
    batch_pairs=0,
    native_base=False,
):
    import ssh_graphics
    import tahoe_metal

    results = {}
    for name, fn in [
        (
            "metal",
            lambda: tahoe_metal.exercise(
                ssh,
                cfg,
                iokit=iokit,
                display=display,
                accelerator=accelerator,
                standalone=standalone,
                batch_pairs=batch_pairs,
                native_base=native_base,
            ),
        ),
        ("graphics", lambda: ssh_graphics.exercise(ssh, cfg, facts)),
    ]:
        path = fn() / "passed.json"
        check(path.is_file(), "回归测试未生成报告")
        results[name] = {"path": str(path.relative_to(ROOT)), "sha256": digest(path)}
        write(folder / "tests.json", results)
    return results


def retained_catalog(code, detail, current, known):
    return (
        code == 71
        and detail.strip()
        == "Kernel request failed: (libkern/kext) kext is in use or retained (cannot unload) (-603946984)"
        and current["disk"] == current["aux"] == current["loaded"] == known["uuid"]
        and current["package"] == known
    )


def restart_idle(guest, sftp, user, bundle, prior):
    from tahoe_boot_display import inspect
    from tahoe_catalog import exposed, owners
    from tahoe_launchd import loaded
    from tahoe_metal import console_ready
    from tahoe_system_metal import PARENT

    console_ready(guest.ssh)
    check(
        guest.read("/usr/bin/stat", "-f", "%Su", "/dev/console") == user
        and guest.observe(sftp, CATALOG, bundle, prior["package"]) == prior
        and not loaded(guest)
        and not inspect(guest)
        and not guest.read("/bin/ls", "-A", PARENT)
        and not exposed(guest)
        and not owners(guest.ssh),
        "准备重启前桌面、驱动或 GPU 服务状态发生变化",
    )
    rc, _, _ = guest.execute(
        ["/sbin/shutdown", "-r", "now"], admin=True, timeout=15, allow_failure=True
    )
    check(rc in (0, -1), "准备重启请求失败")


def driver_connection(user, host_key):
    from tahoe_cua import connection

    check(
        (user is None and host_key is None) or (user and host_key),
        "驱动操作请同时传入 --user 和 --host-key，或都省略以复用 Tahoe 连接配置",
    )
    return connection(user, host_key)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user", help="与 --host-key 一起指定，默认复用 Tahoe CUA 连接配置")
    parser.add_argument("--host-key", help="已核验的 Tahoe SSH 主机公钥指纹")
    parser.add_argument(
        "--driver",
        choices=["probe", "probe-log", "bridge", "accelerator", "metal", "catalog"],
        default="probe",
    )
    parser.add_argument(
        "--batch-pairs", type=int, choices=range(11), default=0, help="追加逐条和批量对照组数"
    )
    parser.add_argument("--standalone", action="store_true", help="追加 VMnet8 独立应用及屏幕核对")
    parser.add_argument("--present", action="store_true", help="桥接驱动回归时核对 VMware 屏幕输出")
    parser.add_argument("action", choices=["build", "status", "deploy", "resume"])
    parser.add_argument(
        "--regress", action="store_true", help="运行后自动验收 Metal 队列、图像回传和 Aqua 状态"
    )
    parser.add_argument("--wait", type=int, help="发布和恢复默认等待 600 秒，0 只提交不操作界面")
    parser.add_argument("--manual-approval", action="store_true", help="跳过客体 CUA 批准与重启")
    opts = parser.parse_args()
    opts.user, opts.host_key = driver_connection(opts.user, opts.host_key)
    release = opts.action in ("deploy", "resume")
    if opts.wait is None:
        opts.wait = 600 if release else 0
    automatic = release and opts.wait > 0 and not opts.manual_approval
    if opts.driver == "metal" and opts.regress:
        opts.standalone = True
    check(
        not opts.batch_pairs or (opts.driver not in ("probe", "probe-log") and opts.regress),
        "批量对照要求图形驱动回归",
    )
    if opts.standalone:
        opts.present = True
    check(
        not opts.present
        or (opts.driver in ("bridge", "accelerator", "metal", "catalog") and opts.regress),
        "显示验收要求桥接或加速器驱动，并启用 --regress",
    )
    check(sys.stdin.isatty(), "请在本机终端执行")
    check(0 <= opts.wait <= 86400, "等待时长超出范围")
    check(
        release or not (opts.regress or opts.wait or opts.manual_approval),
        "请使用 deploy 或 resume",
    )
    BASE.mkdir(exist_ok=True)
    folder = BASE / datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    report = {
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "action": opts.action,
        "clean_checkout": not subprocess.check_output(
            ["git", "status", "--porcelain"], cwd=ROOT
        ).strip(),
        "observations": [],
    }
    name, bundle, files, target, marker = driver_config(opts.driver)
    report.update(bundle=bundle, target=target, sources={k: sha(v) for k, v in files.items()})
    journal = BASE / (sha((opts.host_key + bundle + target["uuid"]).encode()) + ".json")
    login = getpass.getpass("Tahoe local account: ")
    deadline = time.monotonic() + opts.wait
    from tahoe_debug import BootWatch

    watcher = BootWatch(folder)
    first = True
    failures = 0
    retained = None

    def disconnected(reason):
        nonlocal failures
        failures += 1
        report["connectivity"] = {
            "state": "guest_unreachable",
            "reason": reason,
            "failed_checks": failures,
            "last_check": datetime.now().astimezone().isoformat(),
        }
        write(folder / "progress.json", report)
        if automatic and (
            report.get("restart_requested")
            or report.get("approval", {}).get("stage") == "restarting"
        ):
            watcher.poll()

    while True:
        connecting = True
        try:
            try:
                cfg = preflight(require_media=False)
            except ValueError as exc:
                if str(exc) not in (
                    "目标机或 Finder 测试光盘未就绪",
                    "没有唯一有效的测试机 DHCP 租约",
                    "未找到固件引导记录",
                ):
                    raise
                raise ConnectionError("测试机尚未就绪") from exc
            compiling = first and opts.action in ("build", "deploy") and not retained
            with (
                session(cfg, opts.user, opts.host_key, login=login) as ssh,
                ssh.open_sftp() as sftp,
                staging(ssh, sftp) if compiling else nullcontext() as base,
            ):
                guest = Guest(ssh, login)
                facts = guest_info(ssh)
                report["guest"] = facts
                if retained:
                    if guest.boot() == retained["boot"]:
                        if not report.get("restart_requested"):
                            report["restart_requested"] = True
                            write(folder / "progress.json", report)
                            print("系统仍持有旧目录驱动，核对空闲状态并重启一次", flush=True)
                            restart_idle(guest, sftp, opts.user, bundle, retained)
                        raise ConnectionError("等待准备重启完成")
                    report["restart_boot"] = guest.boot()
                    retained = None
                    write(folder / "progress.json", report)
                    continue
                if report.get("connectivity", {}).get("state") == "guest_unreachable":
                    report["connectivity"] = {"state": "reconnected", "failed_checks": failures}
                    write(folder / "progress.json", report)
                connecting = False
                if name in (ACCELERATOR, METAL, CATALOG) and opts.action != "build":
                    _, provider_id, _, provider_target, _ = driver_config("bridge")
                    bridge = guest.observe(sftp, BRIDGE, provider_id, provider_target)
                    check(decide(provider_target["uuid"], bridge) == "running", "桥接驱动尚未就绪")
                    report["provider"] = bridge
                    if name == CATALOG:
                        _, metal_id, _, metal_target, _ = driver_config("metal")
                        backend = guest.observe(sftp, METAL, metal_id, metal_target)
                        check(
                            decide(metal_target["uuid"], backend) == "running", "Metal 驱动未就绪"
                        )
                        report["metal_backend"] = backend
                        report["backend_registry"] = guest.registry(METAL)
                    if name == METAL:
                        _, baseline_id, _, baseline_target, _ = driver_config("accelerator")
                        baseline = guest.observe(sftp, ACCELERATOR, baseline_id, baseline_target)
                        check(
                            decide(baseline_target["uuid"], baseline) == "running",
                            "旧加速器对照未运行",
                        )
                        report["baseline"] = baseline
                if compiling:
                    source, built = build(guest, sftp, base, name, bundle, files, folder)
                    report["build"] = built
                    if name == BRIDGE:
                        report["control"] = test_window(
                            guest, sftp, folder, base + "/build/window-check", "ram"
                        )
                    if opts.action == "build":
                        write(folder / "built.json", report)
                        return 0
                    check(built == target, "编译结果与项目的测试构建清单不符")
                last = json.loads(journal.read_bytes()) if journal.is_file() else None

                def snapshot(last, guest=guest, sftp=sftp):
                    observation = guest.observe(sftp, name, bundle, target)
                    state = decide(target["uuid"], observation, last)
                    item = {"state": state, **observation}
                    if not report["observations"] or item != report["observations"][-1]:
                        print(state, observation["boot"], observation["loaded"], flush=True)
                        report["observations"].append(item)
                        write(folder / "progress.json", report)
                    return state, observation

                state, obs = snapshot(last)
                if first and opts.action == "deploy" and state in ("absent", "different_file"):
                    if obs["package"]:
                        check(name in (PROBE, CATALOG), "其他驱动的升级需要单独核对，未覆盖")
                        if name == CATALOG:
                            version = obs["package"]["version"]
                            check(
                                version
                                in (
                                    "1.0.0",
                                    "1.1.0",
                                    "1.2.0",
                                    "1.3.0",
                                    "1.4.0",
                                    "1.5.0",
                                    "1.6.0",
                                    "1.7.0",
                                    "1.8.0",
                                    "1.9.0",
                                    "1.10.0",
                                    "1.11.0",
                                    "1.12.0",
                                    "1.13.0",
                                    "1.13.1",
                                    "1.13.2",
                                    "1.14.0",
                                    "1.14.1",
                                    "1.15.0",
                                    "1.15.1",
                                    "1.15.2",
                                    "1.16.0",
                                    "1.16.1",
                                ),
                                "未知的目录驱动版本",
                            )
                            known = json.loads(
                                (KERNEL / CATALOG / f"build-{version}.json").read_bytes()
                            )
                        elif opts.driver == "probe-log":
                            known = driver_config("probe")[3]
                        else:
                            known = {
                                "version": "1.0.0",
                                **json.loads(PROBE_EVIDENCE.read_bytes())["code-only"],
                            }
                        check(
                            obs["package"] == known,
                            "拒绝替换非本实验的驱动",
                        )
                        if name == CATALOG and obs["loaded"]:
                            from tahoe_catalog import exposed, graphics_controls, owners

                            check(
                                obs["loaded"] == obs["aux"] == known["uuid"]
                                and not exposed(guest)
                                and not owners(ssh),
                                "旧目录驱动状态不一致或仍有活动设备",
                            )
                            controls = graphics_controls(guest)
                            if controls:
                                # 上次显示实验留下的控制节点会拒绝在线卸载。先让系统正常释放。
                                check(
                                    automatic
                                    and "retained" not in report
                                    and len(controls) == 1
                                    and time.monotonic() < deadline
                                    and controls[0]["IOObjectClass"]
                                    == controls[0]["IOMatchCategory"]
                                    == "JKVgpuDeviceControl"
                                    and controls[0]["IOProviderClass"] == "IOPCIDevice"
                                    and controls[0]["JKFramebufferID"]
                                    and controls[0]["JKAcceleratorID"],
                                    "尚有图形控制节点，未在线卸载目录驱动",
                                )
                                retained = obs
                                report["retained"] = {"observation": obs, "control": controls[0]}
                                write(folder / "progress.json", report)
                                continue
                            rc, out, err = guest.execute(
                                ["/usr/bin/kmutil", "unload", "-b", bundle],
                                admin=True,
                                allow_failure=True,
                            )
                            report["unload"] = {"code": rc, "detail": (out + err)[:1200]}
                            state, obs = snapshot(last)
                            if (
                                automatic
                                and "retained" not in report
                                and time.monotonic() < deadline
                                and retained_catalog(rc, out + err, obs, known)
                            ):
                                retained = obs
                                report["retained"] = {
                                    "observation": obs,
                                    "unload": report["unload"],
                                }
                                write(folder / "progress.json", report)
                                continue
                            write(folder / "progress.json", report)
                            check(rc == 0, f"目录驱动仍在使用，未替换磁盘包，见 {folder}")
                            check(not obs["loaded"] and obs["package"] == known, "目录驱动尚未停用")
                    install(guest, sftp, source, name, bundle, target, obs)
                    state, obs = snapshot(last)
                submit = opts.action in ("deploy", "resume") and state == "ready_to_load"
                if first and opts.action == "deploy" and state == "not_in_collection":
                    submit = True
                first = False
                if submit:
                    last = {"boot": obs["boot"], "target": target["uuid"], "state": "submitting"}
                    write(journal, last)
                    rc, out, err = guest.execute(
                        [
                            "/usr/bin/kmutil",
                            "load",
                            "--bundle-path",
                            f"/Library/Extensions/{name}.kext",
                        ],
                        admin=True,
                        allow_failure=True,
                    )
                    last.update(
                        state=load_result(rc, out + err), code=rc, detail=(out + err)[:1200]
                    )
                    report["request"] = last
                    write(journal, last)
                    state, obs = snapshot(last)
                if state == "running":
                    if last and last["state"] != "running" and opts.action != "status":
                        write(
                            journal,
                            {"boot": obs["boot"], "target": target["uuid"], "state": "running"},
                        )
                    logs = guest.logs(name)
                    report["kernel"] = logs
                    report["startup_marker"] = any(marker in s for s in logs)
                    if name in (ACCELERATOR, METAL, CATALOG):
                        report["registry"] = guest.registry(name)
                        if name == CATALOG:
                            check(
                                report["registry"]["parent"]
                                == report["backend_registry"]["parent"],
                                "控制器和后端未附加到同一桥接服务",
                            )
                        if name == METAL:
                            report["baseline_registry"] = guest.registry(ACCELERATOR)
                            check(
                                report["baseline_registry"]["entry"] != report["registry"]["entry"],
                                "新旧加速器重复",
                            )
                        write(folder / "progress.json", report)
                    else:
                        check(report["startup_marker"], "缺少启动标记")
                    if name == BRIDGE and opts.action != "status":
                        with staging(ssh, sftp) as work:
                            _, rebuilt = build(guest, sftp, work, name, bundle, files, folder)
                            check(rebuilt == target, "运行中驱动与源码重新构建的产物不符")
                            report["iokit"] = test_window(
                                guest, sftp, folder, work + "/build/window-check", "iokit"
                            )
                            write(folder / "progress.json", report)
                    if opts.regress:
                        report["regression"] = regression(
                            ssh,
                            cfg,
                            facts,
                            folder,
                            iokit=name in (BRIDGE, ACCELERATOR, METAL, CATALOG),
                            accelerator=name in (ACCELERATOR, METAL, CATALOG),
                            native_base=name == METAL,
                            standalone=opts.standalone,
                            batch_pairs=opts.batch_pairs,
                            display=(opts.user, login) if opts.present else None,
                        )
                        state, after = snapshot(last)
                        check(state == "running" and after == obs, "验收期间驱动状态变化")
                        if name in (ACCELERATOR, METAL):
                            check(
                                report["registry"] == guest.registry(name), "验收期间节点发生变化"
                            )
                            metal_report = json.loads(
                                (ROOT / report["regression"]["metal"]["path"]).read_bytes()
                            )
                            case = (
                                metal_report["iogpu_app"]
                                if name == METAL
                                else metal_report["windows"]["accelerator"]
                            )
                            port = case["queue"]["accelerator"]
                            check(
                                all(
                                    report["registry"][key] == port[key]
                                    for key in ("entry", "parent")
                                ),
                                "运行时端口与已加载的加速器不符",
                            )
                    check(preflight(require_media=False) == cfg, "验收期间目标或快照链变化")
                    if release:
                        trace = watcher.refresh(guest)
                        if trace:
                            report["boot_trace"] = trace
                    write(folder / "passed.json", report)
                    print("驱动验收通过", folder, flush=True)
                    return 0
                if (
                    opts.action == "status"
                    or state not in TRANSIENT
                    or time.monotonic() >= deadline
                ):
                    return 2
                if automatic and state in ("awaiting_approval", "awaiting_restart"):
                    from tahoe_approval import approve, pending

                    if pending(last, obs, bundle, target):
                        if compiling:
                            # 先退出 staging，避免重启打断临时构建目录的清理。
                            continue

                        def save_approval(request=last):
                            report["request"] = request
                            report["approval"] = request["approval"]
                            write(journal, request)
                            write(folder / "progress.json", report)

                        approve(
                            guest,
                            sftp,
                            opts.user,
                            name,
                            bundle,
                            target,
                            last,
                            obs,
                            deadline,
                            save_approval,
                        )
        except (OSError, EOFError, paramiko.SSHException, subprocess.TimeoutExpired) as exc:
            if (
                isinstance(exc, paramiko.AuthenticationException)
                or (first and not connecting)
                or isinstance(exc, (PermissionError, FileNotFoundError))
            ):
                raise
            previous = report["observations"][-1]["state"] if report["observations"] else None
            if not connecting and (
                not isinstance(
                    exc, (ConnectionError, EOFError, paramiko.SSHException, TimeoutError)
                )
                or previous == "running"
            ):
                raise
            disconnected(type(exc).__name__)
            if time.monotonic() >= deadline:
                print("测试机连接未恢复，已保留进度", folder, flush=True)
                return 2
            print("等待测试机连接恢复", type(exc).__name__, flush=True)
        time.sleep(max(0, min(20, deadline - time.monotonic())))
        if time.monotonic() >= deadline:
            return 2


if __name__ == "__main__":
    with exclusive():
        raise SystemExit(main())
