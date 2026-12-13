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
    check(
        count(4, 8, 0) <= sum(r["count"] for r in tx if not r["result"]), "带变化的事务没有显示回执"
    )
    return {
        "ws": ws,
        "entry": study["entry"],
        "connections": count(1, 4, 0),
        "associated": count(4, 0, 0),
        "begin": count(4, 4, 0),
        "submitted": count(4, 8),
        "empty_completed": count(4, 8, 0),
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


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder", type=Path)
    print(json.dumps(verify(p.parse_args().folder), indent=2))
