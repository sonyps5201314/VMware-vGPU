"""核验登录前显示节点、服务上线后的 Metal 通知、Windows 的提交和回收。"""

import argparse
import json
from pathlib import Path

from prepare_tahoe import check, digest
from tahoe_boot_display import verify as boot
from tahoe_catalog import DEFERRED, display_link, validate_access
from tahoe_hotplug import receipt


def load(path):
    return json.loads(path.read_bytes())


def same_device(before, after):
    check(
        before["MetalPluginName"] is None
        and before["MetalPluginClassName"] is None
        and after
        == before | {"MetalPluginName": "JKIOGPU", "MetalPluginClassName": "JKIOGPUDevice"},
        "激活前已加载插件或重新分配了显示设备",
    )
    return after["IORegistryEntryID"]


def verify_hot(folder):
    run = load(folder / "tested.json")
    entry = same_device(run["node"], run["active_node"])
    check(
        run["clean_checkout"]
        and run["withdrawn"]
        and run["removed"]
        and run["launchd"]["removed"]
        and run["window_server"] == run["ws_after"]
        and run["activated"] == 0
        and run["duplicate"] != 0
        and not run["staged"]["devices"]
        and not run["final"]["devices"]
        and run["staged"]["framebuffers"][0]["lookup"]["accelerator"] == entry
        and run["active"]["default"]["id"] == entry,
        "在线对照没有保持同一显示节点",
    )
    check(
        run["host_sha256"] == digest(folder / "host.txt")
        and run["provider_sha256"] == digest(folder / "provider.txt"),
        "在线对照日志摘要错误",
    )
    validate_access(run["access"]["before_close"], entry, run["node"]["JKPublicationMode"])
    result = receipt(folder, run)
    check(result == run["execution"], "在线对照设备或提交不符")
    return result


def verify(folder):
    run = load(folder / "stopped.json")
    study = boot(folder / "boot")
    start = load(folder / "boot/armed.json")
    entry = same_device(run["display_node"], run["node"])
    route = run["diagnosis"]
    check(
        run["defer"] in DEFERRED
        and run["defer"] == start["mode"]
        and not run["preinstalled"]
        and run["primary"]
        and run["clean_checkout"]
        and start["boot"] != run["boot"] == run["boot_after"]
        and str(study["ws"]["pid"]) == run["window_server"] == run["ws_after"]
        and run["boot_study"] == study
        and entry == study["entry"]
        and run["host_sha256"] == digest(folder / "host.txt")
        and run["provider_sha256"] == digest(folder / "provider.txt")
        and not run["initial"]["devices"]
        and not run["initial"]["default"]
        and not run["final"]["devices"]
        and run["withdrawn"]
        and run["removed"]
        and not run["nodes"]
        and not run["clients"]
        and run["launchd"]["removed"],
        "同一次启动的日志或服务状态不符",
    )
    check(
        run["route"] == display_link(run["active"], entry)
        and run["active"]["default"]["id"] == run["active"]["displays"][0]["gpu"]["id"] == entry
        and run["main_device"]
        == route["current"]
        == route["iokit"]["entry"]
        == route["screen"]["entry"]
        == route["default"]["registry"]
        == entry
        and route["default"]["port"] == route["iokit"]["port"] == route["screen"]["port"] != 0,
        "主屏端口或设备不一致",
    )
    held = receipt(folder, run)
    check(
        held == run["waiting_execution"]
        and any(
            r["kind"] == 1 and r["key"] == 5 and r["result"] == 0 and r["pid"] == held["pid"]
            for r in study["opens"]
        ),
        "早启动客户端未使用系统设备",
    )
    return {
        "boot": run["boot"],
        "mode": run["defer"],
        "entry": entry,
        "client": held,
        "window_server": study["ws"]["pid"],
    }


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path)
    print(json.dumps(verify(p.parse_args().folder), indent=2))
