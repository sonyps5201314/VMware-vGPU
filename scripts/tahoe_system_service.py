"""在已授权的 Tahoe 实验机上前台运行系统 Metal 服务。退出时撤销设备并清理临时插件。"""

import argparse
import getpass
import json
import msvcrt
import signal
import subprocess
import sys
import threading
import time
from contextlib import ExitStack, contextmanager, nullcontext
from datetime import datetime

import tahoe_boot_display as startup
import tahoe_depth
import tahoe_device_queues
import tahoe_graphics_control
import tahoe_hotplug
import tahoe_isolation
import tahoe_prelogin
from client_test import HOST
from paramiko import SSHException
from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_catalog import (
    DEFERRED,
    aqua,
    backend,
    build_probes,
    display_link,
    exposed,
    graphics_controls,
    publication,
)
from tahoe_driver import Guest, driver_config, exclusive, staging, write
from tahoe_launchd import activation, verify_process
from tahoe_metal import console_ready, counters
from tahoe_multiplex import owners
from tahoe_probe import preflight
from tahoe_ssh import guest_info, session
from tahoe_system_metal import existing_build, installed, prepare, route_diagnostic


@contextmanager
def start_session(
    cfg,
    user,
    host_key,
    login,
    folder,
    primary,
    pipe=False,
    surfaces=False,
    preload=None,
    defer=None,
    prelogin=False,
    display_output=False,
):
    if not primary:
        with session(cfg, user, host_key, login=login) as ssh, ssh.open_sftp() as s:
            yield Guest(ssh, login), s, cfg, None
        return
    early = folder / "boot"
    early.mkdir()
    with session(cfg, user, host_key, login=login) as ssh, ssh.open_sftp() as s:
        g = Guest(ssh, login)
        console_ready(ssh)
        check(
            g.read("/usr/bin/stat", "-f", "%Su", "/dev/console") == user, "控制台与登录用户不一致"
        )
        info = startup.arm(
            g,
            s,
            cfg,
            early,
            pci=True,
            metal=True,
            pipe=pipe,
            surfaces=surfaces,
            preload=preload,
            defer=defer,
            prelogin=prelogin,
            display_output=display_output,
        )
        print("已准备一次性主屏节点，正在重启 Tahoe 测试机", flush=True)
        restart_guest(g)
    with reconnected(
        cfg, user, host_key, login, folder, info["boot"], 420 if defer else 210, prelogin=prelogin
    ) as (
        g,
        s,
        current,
    ):
        try:
            yield g, s, current, early
        finally:
            failed = sys.exc_info()[0] is not None
            if prelogin:
                try:
                    tahoe_prelogin.record_declines(g, folder)
                    if failed:
                        ws = g.read("/usr/bin/pgrep", "-x", "WindowServer")
                        tahoe_graphics_control.capture(g, early, ws)
                except (OSError, RuntimeError, ValueError, EOFError, SSHException):
                    print("未能收集登录期资源请求，继续撤销服务", flush=True)
            try:
                if not (early / "removed.json").exists():
                    startup.collect(g, s, early, failed=failed)
            finally:
                if (
                    defer == "control-metal"
                    and (early / "removed.json").exists()
                    and graphics_controls(g)
                ):
                    release_control(g, s, cfg, user, host_key, login, early)


def restart_guest(g):
    try:
        rc, _, _ = g.execute(
            ["/sbin/shutdown", "-r", "now"], admin=True, timeout=15, allow_failure=True
        )
        check(rc in (0, -1), "系统重启请求失败")
    except (EOFError, OSError):
        pass


@contextmanager
def reconnected(cfg, user, host_key, login, folder, previous, timeout, *, prelogin=False):
    deadline = time.monotonic() + timeout
    from tahoe_debug import BootWatch

    watcher = BootWatch(folder)
    time.sleep(12)
    while True:
        with ExitStack() as stack:
            try:
                current = preflight(require_media=False)
                check(
                    current["vmx_pids"] == cfg["vmx_pids"] and current["chains"] == cfg["chains"],
                    "重启期间测试机或磁盘发生变化",
                )
                ssh = stack.enter_context(session(current, user, host_key, login=login))
                g = Guest(ssh, login)
                check(g.boot() != previous, "等待系统重启")
                if prelogin:
                    check(g.read("/usr/bin/pgrep", "-x", "WindowServer"), "等待窗口服务")
                    check(exposed(g) or startup.inspect(g), "等待本次启动任务")
                else:
                    console_ready(ssh)
                    check(
                        g.read("/usr/bin/stat", "-f", "%Su", "/dev/console") == user, "等待桌面登录"
                    )
                s = stack.enter_context(ssh.open_sftp())
            except (
                ValueError,
                RuntimeError,
                OSError,
                EOFError,
                SSHException,
                subprocess.SubprocessError,
            ) as e:
                if time.monotonic() > deadline:
                    raise RuntimeError(f"等待桌面超时，保留启动任务记录 {folder}") from e
                watcher.poll()
                time.sleep(3)
                continue
            if not prelogin:
                watcher.refresh(g)
            yield g, s, current
            return


def release_control(g, s, cfg, user, host_key, login, early):
    from tahoe_launchd import loaded

    end = json.loads((early / "removed.json").read_bytes())
    report = {"before": g.boot(), "retained": graphics_controls(g)}
    (control,) = report["retained"]
    records = [
        json.loads(line)
        for line in (early / "boot.ndjson").read_bytes().splitlines()
        if line.startswith(b'{"version":')
    ]
    check(
        end["boot"] == report["before"]
        and end["removed"]
        and not end["job"]
        and not startup.inspect(g)
        and not loaded(g)
        and not exposed(g)
        and not owners(g.ssh)
        and not g.read("/bin/ls", "-A", startup.PLUGINS)
        and records
        and records[0]["entry"] == control["JKAcceleratorID"]
        and records[0]["mode"] == startup.DEFERRED["control-metal"],
        "未核实保留的控制服务归属或仍有活动图形任务",
    )
    if "prelogin_owner" in json.loads((early / "armed.json").read_bytes()):
        tahoe_prelogin.wait_owner(g, user)
    console_ready(g.ssh)
    check(g.read("/usr/bin/stat", "-f", "%Su", "/dev/console") == user, "控制台用户已变化")
    write(early / "control-retained.json", report)
    print("系统仍持有本次图形控制节点，服务和插件已撤销，正在重启测试机回收", flush=True)
    restart_guest(g)
    with reconnected(cfg, user, host_key, login, early, report["before"], 420) as (after, files, _):
        name, bundle, _, target, _ = driver_config("catalog")
        driver = after.observe(files, name, bundle, target)
        report.update(
            after=after.boot(),
            controls=graphics_controls(after),
            nodes=exposed(after),
            clients=owners(after.ssh),
            driver=driver["loaded"],
        )
        check(
            not report["controls"]
            and not report["nodes"]
            and not report["clients"]
            and not loaded(after)
            and not startup.inspect(after)
            and driver["loaded"] == driver["disk"] == driver["aux"] == target["uuid"],
            "控制服务或目录驱动的最终状态不符",
        )
        write(early / "control-release.json", report)
        print("重启后已核实控制节点撤销和驱动加载", flush=True)


def serve(
    g,
    s,
    cfg,
    folder,
    source,
    seconds=0,
    slots=4,
    transport="auto",
    *,
    pci=False,
    early=None,
    verify_hotplug=False,
    verify_queues=False,
    verify_isolation=False,
    verify_primitive=False,
    verify_arguments=False,
    verify_instancing=False,
    verify_depth=False,
    verify_views=False,
    verify_animation=False,
    verify_output_reuse=False,
    verify_modes=False,
):
    extra_samples = verify_arguments or verify_instancing or verify_depth
    name, bundle, _, target = driver_config("catalog")[:4]
    driver = g.observe(s, name, bundle, target)
    if early:
        pci = True
        early_node = startup.published(g, s, early)
        startup.stage(g, s, early_node, early)
    meta = json.loads((early / "armed.json").read_bytes()) if early else {}
    preload = meta.get("preload")
    defer = meta.get("mode") if meta.get("mode") in DEFERRED else None
    prelogin = "prelogin_owner" in meta
    if defer == "control-metal":
        verify_hotplug = True
    check(not verify_hotplug or defer, "热插拔验收需要延后发布插件")
    check(
        driver["loaded"] == driver["aux"] == target["uuid"]
        and driver["package"] == target
        and (not exposed(g) if not early else exposed(g) == [early_node])
        and not owners(g.ssh),
        "目录驱动、发布节点或窗口状态不符",
    )
    node = g.registry("JKVgpuMetal")
    ws = ["/usr/bin/pgrep", "-x", "WindowServer"]
    info = {
        "boot": g.boot(),
        "guest": guest_info(g.ssh),
        "driver": driver,
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "clean_checkout": not subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT),
        "host_binary_sha256": digest(HOST),
        "vmx": cfg["vmx_pids"],
        "backend": node,
        "console": None if prelogin else console_ready(g.ssh),
        "window_server": g.read(*ws),
        "duration_limit": seconds,
        "pci": pci,
        "primary": bool(early),
        "preinstalled": bool(preload),
        "display_output": bool(meta.get("display_output")),
        "defer": defer,
    }
    if prelogin:
        info["prelogin"] = {"owner": meta["prelogin_owner"], "connected": tahoe_prelogin.seat(g)}
    stop = threading.Event()
    old = signal.signal(signal.SIGINT, lambda *_: stop.set())
    try:
        with staging(g.ssh, s) as root:
            prepare(g, s, root, source, info, service=True, folder=folder)
            if preload:
                check(
                    preload["signed"] == info["signed"] and preload["binaries"] == info["binaries"],
                    "启动前后的 GPU 插件摘要不同",
                )
                startup.boot_files(g, s, info["signed"])
            support = "_launch_activate_socket" in g.read(
                "/usr/bin/xcrun", "nm", "-u", root + "/gpu-provider"
            )
            if transport == "auto":
                transport = "launchd" if support or source is None else "private"
            check(
                transport in ("private", "launchd") and (transport == "private" or support),
                "指定构建不支持系统服务，请省略 --build 重编",
            )
            info["transport"] = transport
            tools = root + "/probes"
            s.mkdir(tools, 0o700)
            info["tools"] = build_probes(g, s, tools, folder)
            if defer == "control-metal":
                query = tahoe_graphics_control.capability_reader(g, s, tools, info)
                info["pipe_query"]["early"] = query(early_node["IORegistryEntryID"], False)

            if verify_primitive or extra_samples:
                import tahoe_primitive

            def build_samples(keep_alive):
                if verify_primitive:
                    info["primitive"] = tahoe_primitive.build(g, s, tools, folder)
                    keep_alive()
                if extra_samples:
                    info["argument_samples"] = {}
                    samples = tahoe_primitive.ARGUMENTS if verify_arguments else ()
                    if verify_instancing:
                        samples += (tahoe_primitive.INSTANCING,)
                    if verify_depth:
                        samples += tahoe_primitive.DEPTH
                    for sample in samples:
                        (folder / sample).mkdir()
                        s.mkdir(tools + "/" + sample, 0o700)
                        info["argument_samples"][sample] = tahoe_primitive.build(
                            g, s, tools + "/" + sample, folder / sample, sample
                        )
                        keep_alive()

            if prelogin:
                info["initial"] = json.loads(g.read(tools + "/metal-discovery", "--devices-only"))
            else:
                if verify_primitive or extra_samples:
                    build_samples(lambda: None)
                info["initial"] = aqua(g, s, tools, "before")
            check(
                not info["initial"]["devices"] and not info["initial"]["default"],
                "已存在其他 Metal 设备，未发布",
            )
            check(not stop.is_set(), "已取消启动")
            close = None
            lease = publication(
                g, root, "serve-pci" if pci else "serve-display", info, observe=True
            )
            if early or verify_primitive or extra_samples:
                diagnose = route_diagnostic(g, s, tools, info)
            if early:
                info["node"] = early_node

                def keep():
                    startup.renew(g, s, early_node)

                def close():
                    startup.stop_publication(g, s, early)
                    info["withdrawn"] = not exposed(g)

                lease = nullcontext((early_node["IORegistryEntryID"], keep, None))
            with (
                tahoe_hotplug.waiting(g, s, tools, folder, info)
                if verify_hotplug
                else nullcontext() as submit,
                activation(g, s, root, cfg, node, info, slots)
                if transport == "launchd"
                else nullcontext() as control,
                nullcontext() if preload else installed(g, s, root, info, before_remove=close),
                backend(
                    g, cfg, root, node, folder, info, slots=slots, foreground=True, control=control
                ) as monitor,
                lease as (entry, renew, access),
            ):
                if control:
                    verify_process(g, info)
                start = time.monotonic()
                if defer:
                    info["display_node"] = early_node
                    early_node = startup.activate(g, s, early_node, defer, early)
                    info["node"] = early_node
                if prelogin:
                    submit(entry)
                    tahoe_prelogin.ready(g, folder, info, monitor, renew, stop)
                    start = time.monotonic()
                    from tahoe_debug import BootWatch

                    BootWatch(folder).refresh(g)
                    renew()
                    info["prelogin_reports"] = tahoe_prelogin.diagnostics(g, s)
                    check(not info["prelogin_reports"], "发现图形组件退出，提前撤销本次服务")
                info["active"] = aqua(g, s, tools, "online")
                info["route"] = display_link(info["active"], entry)
                if defer == "control-metal":
                    (info["control"],) = graphics_controls(g)
                    info["before_transactions"] = tahoe_graphics_control.topology(g)
                    check(
                        info["before_transactions"]["capabilities"]["TransactionsSupported"]
                        is False,
                        "系统应用未提交前已有事务能力",
                    )
                    check(
                        info["control"]["JKAcceleratorID"] == entry,
                        "系统图形控制服务未关联本次发布",
                    )
                if early:
                    renew()
                    info["diagnosis"] = diagnose()
                    if submit and not prelogin:
                        submit(entry)
                        renew()
                    write(folder / "activated.json", info)
                else:
                    access("after_enumeration")
                    if verify_primitive or extra_samples:
                        info["diagnosis"] = diagnose()
                check(
                    info["active"]["default"].get("id") == entry
                    and [d["id"] for d in info["active"]["devices"]] == [entry],
                    "系统默认设备未切换为本次发布的设备",
                )
                (primary,) = [d for d in info["active"]["displays"] if d["main"]]
                info["main_device"] = primary["gpu"].get("id", 0)
                if early:
                    d = info["diagnosis"]
                    check(
                        info["main_device"]
                        == d["current"]
                        == d["default"]["registry"]
                        == d["screen"]["entry"]
                        == d["iokit"]["entry"]
                        == entry
                        and d["screen"]["port"] == d["iokit"]["port"] == d["default"]["port"] != 0,
                        "主屏与默认设备不一致，撤销本次启动",
                    )
                print(
                    f"应用默认 Metal 设备 {entry}，主屏 Metal 设备 {info['main_device'] or '未关联'}，可用队列 {slots}，接入方式 {transport}。按 Q 停止。",
                    flush=True,
                )
                if defer == "control-metal":
                    check(
                        info["waiting_client"]["status"] == 0
                        and info["waiting_client"]["added"]["current"] == entry,
                        "观察应用未收到同一设备的实际拷贝回执",
                    )
                    monitor()
                    info["transaction_enable"] = startup.enable_transactions(g, s, early_node)
                    info["graphics"] = tahoe_graphics_control.topology(g)
                    info["pipe_query"]["ready"] = query(entry, True)
                    renew()
                    monitor()
                    write(folder / "transactions.json", info)
                    print("已验证同一主屏设备在 GPU 提交后开启显示事务", flush=True)
                    if verify_modes:
                        tahoe_graphics_control.exercise_modes(g, s, tools, info, renew, diagnose)
                        write(folder / "modes.json", info["modes"])
                        print("已核对显示模式切换、恢复及同一主屏 GPU 路由", flush=True)
                if prelogin and (verify_primitive or extra_samples):
                    build_samples(renew)
                if verify_queues:
                    info["queue_client"] = tahoe_device_queues.run(g, s, tools, folder, entry)
                    renew()
                    monitor()
                    print("双队列交叉读写与并发回调通过", flush=True)
                if verify_isolation:
                    info["isolation"] = tahoe_isolation.exercise(g, s, tools, folder, entry, renew)
                    monitor()
                    print("故障回调、同槽位复用与原队列继续提交通过", flush=True)
                if verify_animation:
                    import tahoe_core_animation

                    info["animation_client"] = tahoe_core_animation.exercise(
                        g, s, tools, folder, bool(early), renew, monitor, full=info["display_output"]
                    )
                    if verify_output_reuse:
                        info["repeat_client"] = tahoe_core_animation.exercise(
                            g,s,tools,folder,True,renew,monitor,full=True,repeat=True
                        )
                if verify_views:
                    info["view_client"] = tahoe_depth.exercise(
                        g, s, tools, folder, renew, probes={"view": "BufferView.m"}
                    )
                    monitor()
                if verify_depth:
                    info["depth_client"] = tahoe_depth.exercise(g, s, tools, folder, renew)
                    monitor()
                    print("深度读写及大缓冲整块和局部拷贝完成", flush=True)
                if verify_primitive or extra_samples:
                    write(folder / "route.json", {"route": info["diagnosis"]})
                if verify_primitive:
                    info["primitive"]["pid"] = tahoe_primitive.exercise(g, s, tools, folder, renew)
                    monitor()
                    renew()
                    print("已采集 Apple 原版 01-primitive 窗口并关闭应用", flush=True)
                if extra_samples:
                    for sample, metadata in info["argument_samples"].items():
                        metadata["pid"] = tahoe_primitive.exercise(
                            g, s, tools + "/" + sample, folder / sample, renew, sample
                        )
                        renew()
                        monitor()
                        print("已采集 Apple 原版窗口", sample, metadata["pid"], flush=True)
                count = 0
                next_check = start
                reason = "interrupt"
                while not stop.is_set():
                    now = time.monotonic()
                    if sys.stdin.isatty() and msvcrt.kbhit() and msvcrt.getwch() in ("q", "Q"):
                        reason = "keyboard"
                        break
                    if seconds and now - start >= seconds:
                        reason = "limit"
                        break
                    monitor()
                    if now >= next_check:
                        renew()
                        check(g.read(*ws) == info["window_server"], "图形会话已变化，正在撤销设备")
                        count += 1
                        info.update(renewals=count, active_seconds=round(now - start, 3))
                        write(folder / "progress.json", info)
                        next_check = now + 3
                    stop.wait(0.12)
                if prelogin:
                    monitor()
                    info["live_clients"] = tahoe_prelogin.live_clients(g, folder, info)
                info.update(
                    reason=reason,
                    active_seconds=round(time.monotonic() - start, 3),
                )
                print("撤销发布，等待已连接应用退出", flush=True)
                if early and not prelogin:
                    close()
            if verify_hotplug:
                info["waiting_execution"] = tahoe_hotplug.receipt(folder, info)
            info["final"] = aqua(g, s, tools, "after")
        if early:
            info["boot_study"] = startup.collect(g, s, early)
            if defer == "control-metal":
                info["remaining_controls"] = graphics_controls(g)
                info["display_log"] = tahoe_graphics_control.capture(
                    g, early, info["window_server"]
                )
            if preload:
                info["removed"] = json.loads((early / "removed.json").read_bytes())["removed"]
            snaps = [
                json.loads(x)
                for x in (early / "boot.ndjson").read_bytes().splitlines()
                if x.startswith(b'{"version":')
            ]
            info["access"] = {"published": snaps[0], "before_close": snaps[-1]}
            check(
                info["boot_study"]["entry"] == entry
                and len(info["final"]["framebuffers"]) == 1
                and info["final"]["framebuffers"][0]["id"] == info["route"]["framebuffer"]
                and not info["final"]["framebuffers"][0].get("IOAccelTypes")
                and "IOAccelIndex" not in info["final"]["framebuffers"][0]
                and not info["final"]["accelerators"],
                "主屏未正确撤回",
            )
        info.update(
            boot_after=g.boot(),
            ws_after=g.read(*ws),
            nodes=exposed(g),
            clients=owners(g.ssh),
            closed=counters(folder / "provider.log", "MUX_CLOSED"),
        )
        if prelogin:
            check(
                info["final"]["displays"]
                == [disp | {"gpu": {}} for disp in info["active"]["displays"]],
                "停服后显示模式未恢复或主屏 GPU 未撤回",
            )
            info["prelogin_reports"] = tahoe_prelogin.diagnostics(g, s)
            check(not info["prelogin_reports"], "登录前发布引发了新的图形组件诊断报告")
        check(
            info["withdrawn"]
            and info["removed"]
            and (transport == "private" or info["launchd"]["removed"])
            and info["closed"]["released"] == 1
            and info["closed"]["guards"] == 1
            and not info["nodes"]
            and not info["clients"]
            and info["boot_after"] == info["boot"]
            and info["ws_after"] == info["window_server"]
            and all(
                info["initial"][k] == info["final"][k]
                for k in ("devices", "default", "framebuffers", "displays")
                if (k != "framebuffers" or not early) and (k != "displays" or not prelogin)
            )
            and digest(HOST) == info["host_binary_sha256"]
            and preflight(require_media=False) == cfg,
            "停服后的系统设备、主屏路由或会话未恢复",
        )
        if verify_queues:
            info["queue_execution"] = tahoe_device_queues.verify(folder, info)
        if verify_isolation:
            info["isolation_results"] = tahoe_isolation.verify(folder, info)
        if verify_primitive or extra_samples or verify_views or verify_animation or prelogin:
            for key in ("host", "provider"):
                (folder / (key + ".txt")).write_bytes((folder / (key + ".log")).read_bytes())
        if prelogin:
            info["retired_clients"] = tahoe_prelogin.retired_clients(folder, info)
        if verify_animation:
            proof = tahoe_core_animation.verify(folder, info)
            write(folder / "animation" / "verified.json", proof)
            print("系统 CARenderer 五帧合成与 VIX 核验通过，像素", proof["pixels"], flush=True)
            if verify_output_reuse:
                repeat = tahoe_core_animation.verify(folder,info,repeat=True)
                tahoe_core_animation.verify_reuse(proof,repeat)
                write(folder/"repeat"/"verified.json",repeat)
                print("第二个进程复用同一主屏颜色事务，五幅图像摘要一致",flush=True)
        if verify_views:
            info["view_execution"] = tahoe_depth.verify_view(folder, info)
            print("线性纹理建立及两次回读核验通过", flush=True)
        if verify_depth:
            info["depth_execution"] = tahoe_depth.verify(folder, info)
        write(folder / "stopped.json", info)
        if verify_primitive or extra_samples:
            import verify_metalcpp_triangle

            if verify_primitive:
                proof = verify_metalcpp_triangle.verify(folder)
                write(folder / "verification.json", proof)
                print("Apple 窗口 VIX 核验通过，绘制次数", proof["host"]["draws"], flush=True)
            for sample in info.get("argument_samples", {}):
                proof = verify_metalcpp_triangle.verify(folder, sample)
                write(folder / sample / "verification.json", proof)
                print("原版应用窗口核验通过", sample, proof["host"]["draws"], flush=True)
        print("系统 Metal 服务已停止", info["stop"], flush=True)
    finally:
        signal.signal(signal.SIGINT, old)
        write(folder / "progress.json", info)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument("--build", help="复用 artifacts 下已验证的主屏构建，默认从源码构建")
    parser.add_argument("--slots", type=int, choices=range(1, 5), default=4)
    parser.add_argument(
        "--transport",
        choices=("auto", "launchd", "private"),
        default="auto",
        help="新构建默认由 launchd 管理接入，旧构建使用原账号的私人端点",
    )
    parser.add_argument("--seconds", type=int, default=0, help="运行秒数，默认等待 Q 或 Ctrl+C")
    parser.add_argument("--pci", action="store_true", help="将发布节点挂接到 VMware 显示控制器")
    parser.add_argument(
        "--primary",
        action="store_true",
        help="将重启授权的 Tahoe 测试机并保持启动节点，要求主屏 Metal 设备与默认设备一致",
    )
    parser.add_argument(
        "--display-pipe", action="store_true", help="提供显示管线绑定与能力查询，需要 --primary"
    )
    parser.add_argument(
        "--surface-client",
        action="store_true",
        help="同时开放类型 0 的调用方缓冲区表面，需要主屏模式",
    )
    parser.add_argument(
        "--preinstall",
        action="store_true",
        help="在重启前临时安装已通过验收的 GPU 插件，需要 --primary 和 --build",
    )
    publication_options = parser.add_mutually_exclusive_group()
    publication_options.add_argument(
        "--defer-metal",
        choices=tuple(DEFERRED),
        help="待后端就绪后再注册插件，需要 --primary --surface-client。control-metal 在停服后可能再重启一次以回收 AGDC",
    )
    publication_options.add_argument(
        "--immediate-metal", action="store_true", help="保留在启动时一并发布插件属性的旧模式"
    )
    parser.add_argument(
        "--verify-hotplug",
        action="store_true",
        help="在后端上线前启动普通客户端，通过设备加入通知提交复制",
    )
    parser.add_argument(
        "--verify-queues", action="store_true", help="验证同一设备的两条 Metal 命令队列"
    )
    parser.add_argument(
        "--verify-isolation",
        action="store_true",
        help="验证独立应用发生不支持的绘制时，保留其他会话并复用槽位",
    )
    parser.add_argument(
        "--verify-primitive",
        action="store_true",
        help="启动 Apple 原版 01-primitive 并用客体 CUA 定位，VIX 核验",
    )
    parser.add_argument(
        "--verify-arguments",
        action="store_true",
        help="运行 Apple 原版参数缓冲和旋转三角形，检查 VIX 像素",
    )
    parser.add_argument(
        "--verify-instancing",
        action="store_true",
        help="运行 Apple 原版索引实例化绘制并核对三个时刻的 VIX 画面",
    )
    parser.add_argument(
        "--verify-core-animation", action="store_true", help="使用系统 CARenderer 在 1080p 可见窗口合成图层"
    )
    parser.add_argument(
        "--verify-views", action="store_true", help="验证托管缓冲纹理与修改后的整图回读"
    )
    parser.add_argument(
        "--verify-depth",
        action="store_true",
        help="核对深度读写、大缓冲区和原版透视、光照示例的 VIX 画面",
    )
    parser.add_argument(
        "--verify-modes",
        action="store_true",
        help="在 control-metal 模式开启显示事务后切换并恢复主屏分辨率",
    )
    parser.add_argument(
        "--prelogin",
        action="store_true",
        help="控制模式使用已验收构建在登录前启动 GPU 服务并验证提交",
    )
    parser.add_argument("--display-output", action="store_true", help="由本次主屏颜色事务驱动全屏显示输出")
    parser.add_argument("--verify-output-reuse",action="store_true",help="由两个独立的全屏客户端依次验证同一显示控制应答")
    args = parser.parse_args()
    check(not args.verify_output_reuse or (args.display_output and args.verify_core_animation),
          "跨进程验证需要 --display-output 和 --verify-core-animation")
    check(not args.display_output or
          (args.primary and args.surface_client and not args.immediate_metal and not args.preinstall
           and args.defer_metal in (None,"rematch-metal","control-metal")), "显示输出需要主屏表面和匹配模式")
    check(not args.verify_core_animation or args.transport != "private", "Core Animation 验证需要系统域服务")
    check(not args.verify_views or args.transport != "private", "线性纹理验证需要系统域服务")
    check(
        not args.prelogin or (args.defer_metal == "control-metal" and args.build),
        "登录前启动需要 --defer-metal control-metal 和已验收的 --build",
    )
    check(
        not args.verify_modes or args.defer_metal == "control-metal",
        "切换显示模式需要 control-metal",
    )
    check(
        not args.verify_isolation or (args.slots >= 2 and args.transport != "private"),
        "隔离验收需要至少两个槽位和系统服务",
    )
    if (
        args.primary
        and args.surface_client
        and not (args.preinstall or args.immediate_metal or args.defer_metal)
    ):
        args.defer_metal = "rematch-metal"
    check(
        not args.defer_metal or (args.primary and args.surface_client and not args.preinstall),
        "延后发布需要 --primary --surface-client 且不能同时预装插件",
    )
    check(not args.verify_hotplug or args.defer_metal, "热插拔验收需要 --defer-metal")
    check(
        not args.preinstall or (args.primary and args.build), "启动前安装需要 --primary 和 --build"
    )
    check(not (args.display_pipe or args.surface_client) or args.primary, "显示管线需要 --primary")
    check(args.seconds >= 0, "时长不能为负数")
    source = (CACHE / args.build).resolve() if args.build else None
    if source is not None:
        check(source.parent == CACHE.resolve() and source.is_dir(), "构建目录错误")
        if args.primary:
            check(existing_build(source).get("pci"), "主屏路径需要支持 PCI 的已验收构建")
    check(not args.primary or args.transport != "private", "主屏模式需要系统域服务")
    cfg = preflight(require_media=False)
    folder = CACHE / datetime.now().strftime("system-service-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    login = getpass.getpass("Tahoe local account: ")
    with (
        exclusive(),
        start_session(
            cfg,
            args.user,
            args.host_key,
            login,
            folder,
            args.primary,
            args.display_pipe,
            args.surface_client,
            source if args.preinstall else None,
            args.defer_metal,
            prelogin=args.prelogin,
            display_output=args.display_output,
        ) as (
            g,
            s,
            cfg,
            early,
        ),
    ):
        serve(
            g,
            s,
            cfg,
            folder,
            source,
            args.seconds,
            args.slots,
            args.transport,
            pci=args.pci,
            early=early,
            verify_hotplug=args.verify_hotplug,
            verify_queues=args.verify_queues,
            verify_isolation=args.verify_isolation,
            verify_primitive=args.verify_primitive,
            verify_arguments=args.verify_arguments,
            verify_instancing=args.verify_instancing,
            verify_depth=args.verify_depth,
            verify_views=args.verify_views,
            verify_animation=args.verify_core_animation,
            verify_output_reuse=args.verify_output_reuse,
            verify_modes=args.verify_modes,
        )
    if args.defer_metal == "control-metal":
        proof = tahoe_graphics_control.verify(folder)
        write(folder / "control.json", proof)
        print("主屏控制服务配对", proof["paired"], "窗口服务读取显示表", proof["ws_display_reads"])
    if args.prelogin:
        trace = tahoe_prelogin.verify(folder)
        write(folder / "boot-gpu.json", trace)
        check(trace["before_login"], "GPU 服务正常，但未证明在桌面登录之前完成工作")
        print("已核实登录前提交，早于窗口服务首次打开管线", trace["before_pipe_open"])
