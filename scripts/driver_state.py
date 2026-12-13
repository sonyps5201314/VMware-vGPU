"""判定同一个 Tahoe 驱动构建在磁盘、辅助内核集合和当前内核中的状态。"""

import re
from uuid import UUID


def matching(lines, bundle_id):
    pattern = rf"(?<![\w.-]){re.escape(bundle_id)}(?![\w.-])"
    return [line.strip() for line in lines.splitlines() if re.search(pattern, line)]


def identity(lines, bundle_id):
    rows = matching(lines, bundle_id)
    if not rows:
        return None
    ids = re.findall(r"(?<![0-9a-fA-F])[0-9a-fA-F-]{36}(?![0-9a-fA-F])", rows[0])
    if len(rows) != 1 or len(ids) != 1:
        raise ValueError("无法唯一确定驱动 UUID")
    return str(UUID(ids[0])).upper()


def attached_node(roots, nodes, name):
    def one(records, cls):
        if isinstance(records, dict):
            records = [records]
        matches = [x for x in records if x.get("IOObjectClass") == cls]
        if len(matches) != 1:
            raise ValueError(f"无法唯一确定 IORegistry 中的 {cls}")
        record = matches[0]
        if record.get("IORegistryEntryName") != cls or record.get("IORegistryEntryID", 0) <= 0:
            raise ValueError("节点名称或编号无效")
        return record

    def check_device(record, cls):
        if (
            record.get("CFBundleIdentifier") != "local.jk." + cls
            or record.get("JKWindowSize") != 393216
            or record.get("JKWindowABI") != 1
        ):
            raise ValueError("节点标识或窗口协议不符")

    root = one(roots, "JKVgpuBridge")
    child = one(root.get("IORegistryEntryChildren", []), name)
    node = one(nodes, name)
    check_device(root, "JKVgpuBridge")
    check_device(node, name)
    entry = node["IORegistryEntryID"]
    parent = root["IORegistryEntryID"]
    if (
        entry != child["IORegistryEntryID"]
        or entry == parent
        or node.get("IOProviderClass") != "JKVgpuBridge"
    ):
        raise ValueError("加速器与桥接服务的父子关系不符")
    return {"class": name, "entry": entry, "parent": parent, "abi": 1, "window": 393216}


def load_result(rc, text):
    if rc == 27 and "not approved to load" in text:
        return "awaiting_approval"
    if rc == 29 and "Bad code signature" in text:
        return "signature_rejected"
    if rc == 0:
        return "load_requested"
    return "request_failed"


def decide(target, observation, last=None):
    """以实际 UUID 为准。待批准的版本只有在 AuxKC 更新后才可继续。"""
    disk, aux, live = (observation[key] for key in ("disk", "aux", "loaded"))
    if disk != target:
        return "different_file" if disk else "absent"
    if live and live != target:
        return "old_driver_running"
    if live == target:
        return "running" if aux == target else "runtime_mismatch"
    if last and last["target"] == target:
        state = last["state"]
        if state in ("signature_rejected", "request_failed"):
            return state
        if state == "awaiting_approval" and aux == target and last["boot"] == observation["boot"]:
            return "awaiting_restart"
        if last["boot"] == observation["boot"] and state in (
            "submitting",
            "load_requested",
            "awaiting_approval",
            "awaiting_restart",
        ):
            return state
        if state == "awaiting_approval" and aux != target:
            return state
    if aux == target:
        return "ready_to_load"
    return "awaiting_restart" if last and last["target"] == target else "not_in_collection"


def validate_window(mode, client, host):
    def check(ok, message):
        if not ok:
            raise ValueError(message)

    check(mode in ("ram", "iokit"), "窗口类型错误")
    lines = re.findall(
        r"^WINDOW mode=(\w+) commands=(\d+) checked=(\d+) gpu_ns=(\d+)$", client, re.MULTILINE
    )
    check(
        len(lines) == 1 and lines[0][:3] == (mode, "96", "3145728") and int(lines[0][3]) > 0,
        "客户端未使用目标窗口或 GPU 计数不符",
    )
    check(
        ("IOKit ABI=1 bytes=393216" in client.splitlines()) == (mode == "iokit"), "实际映射状态不符"
    )
    check(
        host.splitlines().count("RGFX05 created=2 slots=2 submits=96 upload=65536 readback=3145728")
        == 1,
        "宿主计数不符",
    )
    return {"mode": mode, "commands": 96, "checked_bytes": 3145728, "gpu_ns": int(lines[0][3])}
