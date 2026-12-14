"""核对由系统显示服务发出的显示事务及其失败范围。"""

import argparse
import json
from pathlib import Path

from prepare_tahoe import check, digest
from tahoe_boot_display import verify as verify_boot
from tahoe_multiplex import fields

FLAGS = {
    1: "plane",
    2: "surface_id_present",
    4: "requires_notification",
    8: "matrix",
    16: "timestamp",
    32: "options",
    64: "iosurface",
    128: "payload",
    256: "gamma",
}


def verify(path):
    study = verify_boot(path / "boot")
    stop = json.loads((path / "stopped.json").read_bytes())
    check(
        study == stop["boot_study"]
        and stop["withdrawn"]
        and stop["removed"]
        and stop["launchd"]["removed"]
        and not stop["nodes"]
        and not stop["clients"]
        and stop["window_server"] == str(study["ws"]["pid"]) == stop["ws_after"]
        and stop["boot"] == stop["boot_after"]
        and stop["main_device"] == study["entry"] == stop["diagnosis"]["current"],
        "启动、主屏或撤销记录错误",
    )
    check(
        digest(path / "provider.txt") == stop["provider_sha256"]
        and digest(path / "host.txt") == stop["host_sha256"],
        "GPU 服务日志摘要错误",
    )
    ws = study["ws"]["pid"]
    peers = [
        fields(x, b"SYSTEM_QUEUE")
        for x in (path / "provider.txt").read_bytes().splitlines()
        if x.startswith(b"SYSTEM_QUEUE ")
    ]
    check(
        len(peers) == stop["stop"]["sessions"] and len({p["slot"] for p in peers}) == len(peers),
        "队列数量或归属错误",
    )
    rows = study["window_server"]

    def count(kind, method, code=None):
        return sum(
            r["count"]
            for r in rows
            if r["kind"] == kind and r["key"] == method and (code is None or r["result"] == code)
        )

    tx = [r for r in rows if r["kind"] == 5]
    masks = [r for r in rows if r["kind"] == 6]
    check(
        count(1, 4, 0) >= count(4, 0, 0) > 0
        and count(4, 4, 0) >= count(4, 8) > 0
        and count(4, 8) == sum(r["count"] for r in tx) == sum(r["count"] for r in masks),
        "显示事务数量不一致",
    )
    inputs = [r for r in rows if r["kind"] == 11]
    decoded = [r for r in rows if r["kind"] == 12]
    applied = [r for r in rows if r["kind"] == 13]
    kept = [r for r in rows if r["kind"] == 14]
    errors = [r for r in rows if r["kind"] == 15]
    linear = [r for r in rows if r["kind"] == 16]
    if linear:
        check(
            sum(r["count"] for r in linear) == sum(r["count"] for r in errors)
            and count(16, 1, 1) >= sum(r["count"] for r in kept),
            "直通请求的输入或输出表并非线性",
        )
    if errors:
        max_rounding = 1 if linear else 0
        check(
            sum(r["count"] for r in errors) == sum(r["count"] for r in decoded if not r["result"])
            and sum(r["count"] for r in errors if r["result"] <= max_rounding)
            >= sum(r["count"] for r in kept),
            "输入颜色表偏差统计与直通状态不一致",
        )
    check(all(r["key"] in (0, 1) for r in kept), "非线性颜色表不能直通")
    updated = sum(r["count"] for r in applied if not r["result"])
    unchanged = sum(r["count"] for r in kept if not r["result"])
    attempts = sum(r["count"] for r in applied + kept)
    empty = count(4, 8, 0) - updated - unchanged
    notified = sum(r["count"] for r in rows if r["kind"] == 21 and not r["result"])
    empty_notified = sum(r["count"] for r in tx if r["result"] == 4)
    check(
        0 <= empty <= count(5, 280, 0) + count(5, 264, 0) + min(notified, empty_notified),
        "带变化的事务没有显示回执",
    )
    check(
        attempts <= sum(r["count"] for r in tx if r["result"] in (256, 260))
        and attempts <= sum(r["count"] for r in decoded if not r["result"]) <= count(4, 7, 0)
        and sum(r["count"] for r in decoded) <= sum(r["count"] for r in inputs),
        "颜色表接收、解析和应用数量不符",
    )
    for code in {r["result"] for r in applied + kept}:
        check(
            sum(r["count"] for r in applied + kept if r["result"] == code) <= count(4, 8, code),
            "显示事务没有传递颜色处理的返回状态",
        )
    result = {
        "ws": ws,
        "entry": study["entry"],
        "connections": count(1, 4, 0),
        "associated": count(4, 0, 0),
        "begin": count(4, 4, 0),
        "submitted": count(4, 8),
        "empty_completed": empty,
        "rejected": count(4, 8) - count(4, 8, 0),
        "surface_attempts": count(1, 0),
        "surface_opens": count(1, 0, 0),
        "metal_opens": count(1, 5, 0),
        "render_queues": [p["slot"] for p in peers if p["client"] == ws],
        "payloads": [
            {
                "size": r["key"],
                "count": r["count"],
                "fields": [name for bit, name in FLAGS.items() if r["result"] & bit],
            }
            for r in tx
        ],
        "dirty": [
            {"mask": hex(r["key"] | (r["result"] << 32)), "count": r["count"]} for r in masks
        ],
    }
    if inputs:
        result["gamma"] = {
            "requests": [
                {"selector": r["key"], "bytes": r["result"], "count": r["count"]} for r in inputs
            ],
            "decoded": [
                {
                    "entries": r["key"],
                    "action": ("stage", "ignored", "invalid", "unsupported")[r["result"]],
                    "count": r["count"],
                }
                for r in decoded
            ],
            "framebuffer": [
                {
                    "curve": ("disabled", "identity", "custom")[r["key"]],
                    "status": hex(r["result"]),
                    "count": r["count"],
                }
                for r in applied
            ],
            "completed": updated,
        }
        if errors:
            result["gamma"]["source"] = [
                {"different": r["key"], "max_error_16bit": r["result"], "count": r["count"]}
                for r in errors
            ]
        if linear:
            result["gamma"]["linear"] = [
                {"source": bool(r["key"]), "output": bool(r["result"]), "count": r["count"]}
                for r in linear
            ]
        if kept:
            result["gamma"]["unchanged"] = unchanged
            result["gamma"]["passthrough"] = [
                {
                    "curve": ("disabled", "identity")[r["key"]],
                    "status": hex(r["result"]),
                    "count": r["count"],
                }
                for r in kept
            ]
    measurement = path / "screen-gamma.json"
    if measurement.is_file() or (path / "screen-gamma.c").is_file():
        reading = json.loads(measurement.read_bytes())
        check(
            reading["boot"] == stop["boot_after"]
            and reading["source"] == digest(path / "screen-gamma.c")
            and reading["reply"].split()[1:]
            == ["capacity=256", "rc=0", "n=256", "identity_error=0", "lo=0", "hi=1"],
            "主屏颜色回读来源或结果不符",
        )
    return result


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path)
    print(json.dumps(verify(p.parse_args().folder), indent=2))
