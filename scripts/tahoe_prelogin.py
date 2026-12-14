"""在已核对的专用 Tahoe 启动会话中，先建立 GPU 服务再等待桌面。"""

import json
import plistlib
import re
import time
from pathlib import Path

from prepare_tahoe import check, digest
from tahoe_driver import write
from tahoe_metal import console_ready, counters
from tahoe_multiplex import fields
from tahoe_ssh import command


def owner(g):
    user = g.ssh.get_transport().get_username()
    uid = int(g.read("/usr/bin/id", "-u", user))
    console_ready(g.ssh)
    check(
        user != "root"
        and uid > 0
        and int(g.read("/usr/bin/stat", "-f", "%u", "/dev/console")) == uid,
        "启动前需要核对测试账号与已登录的控制台",
    )
    return {"user": user, "uid": uid, "boot": g.boot()}


def seat(g):
    uid = int(g.read("/usr/bin/stat", "-f", "%u", "/dev/console"))
    root = plistlib.loads(command(g.ssh, ["/usr/sbin/ioreg", "-a", "-l", "-d", "1"]))
    logged = [
        s
        for s in root.get("IOConsoleUsers", [])
        if s.get("kCGSSessionOnConsoleKey") and s.get("kCGSessionLoginDoneKey")
    ]
    return {
        "uid": uid,
        "logged": len(logged),
        "locked": any(s.get("CGSSessionScreenIsLocked") for s in logged),
        "second": int(g.read("/bin/date", "+%s")),
    }


def authorize(g, state, user, uid, display):
    early = state["prelogin"]
    current = seat(g)
    check(
        state["primary"]
        and state["defer"] == "control-metal"
        and state["boot"] == g.boot() != early["owner"]["boot"]
        and (early["owner"]["user"], early["owner"]["uid"]) == (user, uid)
        and current["uid"] in (0, display, uid)
        and (not current["logged"] or current["uid"] == uid),
        "启动前后测试账号、设备或图形会话不匹配",
    )
    early["activation_seat"] = current


def wait_owner(g, user):
    until = time.monotonic() + 420
    while True:
        state = seat(g)
        if state["logged"]:
            check(
                g.read("/usr/bin/stat", "-f", "%Su", "/dev/console") == user,
                "控制台用户已变化",
            )
            return
        check(time.monotonic() < until, "等待原用户图形会话超时")
        time.sleep(2)


def ready(g, folder, info, monitor, renew, stop):
    trace = info["prelogin"]
    trace["copy"] = counters(folder / "waiting.txt", "SYSTEM_BOOT_COPY")
    trace["after_copy"] = seat(g)
    write(folder / "prelogin.json", trace)
    check(
        info["waiting_client"]["status"] == 0
        and trace["copy"]["actor_uid"] == trace["owner"]["uid"],
        "登录前观察程序没有完成实际 Metal 提交",
    )
    print(
        "GPU 复制完成，当前控制台 UID",
        trace["copy"]["console_uid"],
        "等待登录",
        flush=True,
    )
    until = time.monotonic() + 420
    while not stop.is_set():
        renew()
        monitor()
        check(
            g.read("/usr/bin/pgrep", "-x", "WindowServer") == info["window_server"],
            "等待桌面时 WindowServer 已更换",
        )
        now = seat(g)
        check(
            now["uid"] in (0, info["launchd"]["display_uid"], trace["owner"]["uid"]),
            "其他用户接管了桌面",
        )
        if now["logged"]:
            check(
                now["logged"] == 1
                and now["uid"] == trace["owner"]["uid"]
                and not now["locked"],
                "登录后的图形会话不匹配",
            )
            info["console"] = console_ready(g.ssh)
            trace["desktop"] = now
            write(folder / "prelogin.json", trace)
            return
        check(time.monotonic() < until, "等待桌面登录超时")
        stop.wait(1.2)
    raise RuntimeError("等待桌面期间取消启动")


def diagnostics(g, s):
    start = int(
        re.search(r"sec = (\d+)", g.read("/usr/sbin/sysctl", "-n", "kern.boottime"))[1]
    )
    reports = []
    for folder in (
        "/Library/Logs/DiagnosticReports",
        s.normalize(".") + "/Library/Logs/DiagnosticReports",
    ):
        for entry in s.listdir_attr(folder):
            name = entry.filename
            if entry.st_mtime < start or not name.endswith((".ips", ".crash")):
                continue
            with s.open(folder + "/" + name, "rb") as f:
                data = f.read(min(entry.st_size, 8 * 1024 * 1024))
            if b"JKIOGPU" in data or name.startswith("WindowServer-"):
                reports.append(name)
    return sorted(reports)


def record_declines(g, folder):
    rule = 'eventMessage BEGINSWITH "JKGPU_" OR (process == "launchd" AND eventMessage CONTAINS "SIGABRT")'
    rc, out, _ = g.execute(
        [
            "/usr/bin/log",
            "show",
            "--last",
            "boot",
            "--style",
            "compact",
            "--predicate",
            rule,
        ],
        admin=True,
        timeout=24,
        allow_failure=True,
    )
    events = [
        line.strip()
        for line in out.splitlines()
        if "JKGPU_" in line or "SIGABRT" in line
    ]
    write(
        folder / "client-events.json",
        {"boot": g.boot(), "status": rc, "events": events},
    )


def live_clients(g, folder, run):
    # 只核对这次服务尚未结束的队列，不记录应用命令行或完整路径。
    active = {}
    for row in (folder / "provider.log").read_bytes().splitlines():
        if row.startswith(b"SYSTEM_QUEUE "):
            peer = fields(row, b"SYSTEM_QUEUE")
            active[peer["slot"]] = peer
        elif row.startswith((b"MUX_DONE ", b"MUX_CANCEL ", b"MUX_REJECT ")):
            active.pop(fields(row, row.split(b" ", 1)[0])["slot"], None)
    peers = []
    for peer in active.values():
        rc, out, _ = g.execute(
            ["/bin/ps", "-p", str(peer["client"]), "-o", "pid=,uid=,comm="], allow_failure=True
        )
        if not rc:
            pid, uid, path = out.strip().split(None, 2)
            if (int(pid), int(uid)) == (peer["client"], peer["uid"]):
                peers.append(peer | {"name": Path(path).name})
    check(g.boot() == run["boot"], "采集队列身份期间系统已经重启")
    return peers


def retired_clients(folder, run):
    provider = (folder / "provider.txt").read_bytes().splitlines()
    host = (folder / "host.txt").read_bytes().splitlines()
    check(
        "prelogin" in run
        and run["ready"]["type"] == 0x4A4B2001
        and digest(folder / "provider.txt") == run["provider_sha256"]
        and digest(folder / "host.txt") == run["host_sha256"],
        "启动服务关闭记录来源不符",
    )
    (drain,) = [i for i, t in enumerate(provider) if t.startswith(b"LIVE_DRAIN ")]
    (stop,) = [i for i, t in enumerate(provider) if t.startswith(b"LIVE_STOP ")]
    (closed,) = [i for i, t in enumerate(provider) if t.startswith(b"MUX_CLOSED ")]
    check(
        drain < stop < closed
        and fields(provider[closed], b"MUX_CLOSED") == run["closed"]
        and run["closed"]["released"] == run["closed"]["guards"] == 1
        and fields(provider[stop], b"LIVE_STOP") == run["stop"],
        "窗口回收顺序不符",
    )
    clients = [
        fields(t, b"SYSTEM_QUEUE") for t in provider if t.startswith(b"SYSTEM_QUEUE ")
    ]
    starts = [
        (i, fields(t, b"MUX_RETIRE"))
        for i, t in enumerate(provider)
        if t.startswith(b"MUX_RETIRE ")
    ]
    ends = [
        (i, fields(t, b"MUX_RETIRED"))
        for i, t in enumerate(provider)
        if t.startswith(b"MUX_RETIRED ")
    ]
    releases = [
        fields(t, b"LIVE_RELEASE") for t in host if t.startswith(b"LIVE_RELEASE ")
    ]
    check(
        len(starts) == len(ends) == len({r["slot"] for _, r in starts})
        and len(starts) <= fields(provider[drain], b"LIVE_DRAIN")["active"]
        and len(clients)
        == len({r["slot"] for r in clients})
        == run["stop"]["sessions"],
        "保留队列数或身份不符",
    )
    result = []
    for i, start in starts:
        token = start["slot"]
        (client,) = [c for c in clients if c["slot"] == token]
        ((j, end),) = [e for e in ends if e[1]["slot"] == token]
        (release,) = [r for r in releases if r["token"] == token]
        check(
            drain < i < j < stop
            and start["pending"] == 0
            and start["client"]
            == client["client"]
            == end["client"]
            != run["waiting_client"]["pid"]
            and client["uid"]
            in (run["launchd"]["owner"], run["launchd"]["display_uid"])
            and release["cancelled"] == 1
            and (release["frames"], release["down"]) == (end["frames"], end["down"]),
            "未确认停服前的队列归属、请求排空或宿主回收",
        )
        item = {"start": start, "end": end, "host": release}
        if "live_clients" in run:
            prefix = f"MUX_TRACE slot={token} ".encode()
            (usage,) = [
                fields(line[len(prefix):], b"METAL_DISCONNECTED")
                for line in host if line.startswith(prefix + b"METAL_DISCONNECTED ")
            ]
            check(
                usage["completed"] >= start["submits"]
                and usage["empty"] + usage["empty_blits"] <= usage["completed"]
                and usage["draws"] >= usage["layers"],
                "停服时后台客户端的完成统计不一致",
            )
            matches = [p for p in run["live_clients"] if p["slot"] == token]
            if matches:
                (person,) = matches
                check(all(person[k] == client[k] for k in client), "停服时队列身份不同")
                item["name"] = person["name"]
            item["activity"] = usage
        result.append(item)
    return result


def verify(folder):
    from tahoe_graphics_control import verify as graphics
    from verify_deferred_metal import verify as notification

    folder = Path(folder)
    run = json.loads((folder / "stopped.json").read_bytes())
    meta = json.loads((folder / "boot/armed.json").read_bytes())
    state = json.loads((folder / "prelogin.json").read_bytes())
    trace = run["prelogin"]
    owner = trace["owner"]
    copy = trace["copy"]
    records = [
        json.loads(t) for t in (folder / "boot/boot.ndjson").read_bytes().splitlines()
    ]
    (signal,) = [t for t in records if "activate" in t]
    (transaction,) = [t for t in records if "transactions" in t]
    (assigned,) = [t for t in records if "owner_status" in t]
    check(
        state == trace
        and retired_clients(folder, run) == run["retired_clients"]
        and assigned["owner_status"] == 0
        and assigned["owner_uid"] == owner["uid"]
        and assigned["time_us"] < signal["time_us"]
        and run["ready"]["type"] == 0x4A4B2001
        and run["launchd"]["spec"]["ProgramArguments"][-1] == str(run["main_device"])
        and owner == meta["prelogin_owner"]
        and owner["boot"] == meta["boot"] != run["boot"]
        and not run["prelogin_reports"]
        and copy == counters(folder / "waiting.txt", "SYSTEM_BOOT_COPY")
        and copy["pid"] == run["waiting_client"]["pid"]
        and owner["uid"] == copy["actor_uid"] == run["launchd"]["verified"]["uid"]
        and run["launchd"]["spec"]["UserName"] == owner["user"]
        and trace["desktop"]["logged"] == 1
        and not trace["desktop"]["locked"]
        and trace["desktop"]["uid"] == owner["uid"]
        and signal["time_us"] <= copy["time_us"] < transaction["time_us"]
        and digest(folder / "waiting.txt") == run["waiting_client"]["log"],
        "登录前后图形服务身份、时序或健康检查不符",
    )
    hot = notification(folder)
    gfx = graphics(folder)
    check(
        hot["entry"] == gfx["tree"]["accelerator"] == run["main_device"]
        and gfx["paired"],
        "主屏设备与启动观察者不一致",
    )
    ws = gfx["ws"]
    events = run["access"]["before_close"]["rows"]
    (mapping,) = [r for r in events if r["kind"] == 1 and r["key"] == 0x4A4B2001]
    check(
        mapping["count"] == 1
        and mapping["result"] == 0
        and mapping["pid"] == run["ready"]["pid"] == run["launchd"]["verified"]["pid"],
        "启动 GPU 窗口和服务不对应",
    )
    ws_first = min(
        r["first"]
        for r in events
        if r["pid"] == ws and r["kind"] == 1 and r["key"] == 4
    )
    opened = gfx["transactions"]["order"][1]
    memory = sorted((r for r in events if r["kind"] == 26), key=lambda r: r["first"])
    check(
        [(r["pid"], r["key"], r["count"], r["result"]) for r in memory]
        == [(mapping["pid"], key, 1, 0) for key in (0, 1)]
        and mapping["first"] < memory[0]["first"] < opened
        and gfx["transactions"]["order"][-1] < memory[1]["first"],
        "未观察到原服务在授权结束后取得同一窗口的解除映射描述符",
    )
    before = all(
        x["logged"] == 0 and x["uid"] in (0, run["launchd"]["display_uid"])
        for x in (trace["activation_seat"], trace["after_copy"])
    ) and copy["console_uid"] in (0, run["launchd"]["display_uid"])
    return {
        "boot": run["boot"],
        "before_login": before,
        "copy": copy,
        "before_pipe_open": opened < ws_first,
        "observer_open": opened,
        "first_ws_pipe": ws_first,
        "entry": hot["entry"],
        "mapping": mapping,
        "memory": memory,
        "provider_pid": run["launchd"]["verified"]["pid"],
        "window_server": ws,
        "gpu_ns": run["waiting_execution"]["host"]["gpu_ns"],
        "ws_device_opens": gfx["ws_device_opens"],
        "plugin_refusals": gfx["plugin_refusals"],
    }
