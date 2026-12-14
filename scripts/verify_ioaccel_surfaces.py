"""核对类型 0 的主屏表面、区域登记和读写锁，独立于应用的 Metal 计数。"""

import argparse
import json
from pathlib import Path

from prepare_tahoe import check
from tahoe_boot_display import verify as boot
from tahoe_ioaccel_surface import verify as client
from verify_display_transactions import verify as transactions

STAGES = {
    1: "pipe_owner",
    2: "mode",
    3: "bounds",
    4: "aperture",
    5: "existing_mapping",
    6: "reference",
}


def verify(path):
    caller = client(path / "caller")
    server = transactions(path)
    study = boot(path / "boot")
    rows = study["window_server"]

    def total(kind, key, code=None):
        return sum(
            r["count"]
            for r in rows
            if r["kind"] == kind and r["key"] == key and (code is None or r["result"] == code)
        )

    check(
        total(1, 0, 0) == server["surface_opens"] > 0 and total(7, 7, 0) > 0,
        "无法验证独立表面或主屏访问",
    )
    stages = [
        {"stage": STAGES[r["key"]], "status": hex(r["result"]), "count": r["count"]}
        for r in rows
        if r["kind"] == 10
    ]
    roles = {}
    for name, lock, release in (("read", 0, 1), ("write", 3, 4)):
        made = total(7, lock, 0)
        dropped = total(7, release, 0)
        check(dropped <= made, "解锁记录多于成功锁定")
        roles[name] = {"requests": total(7, lock), "acquired": made, "released": dropped}
    check(total(10, 6, 0) <= sum(v["acquired"] for v in roles.values()), "映射成功数量超过实际锁定")
    check(total(7, 10, 0) <= roles["write"]["released"], "刷新成功数超过写锁释放数")
    return {
        "entry": study["entry"],
        "ws": server["ws"],
        "surfaces": server["surface_opens"],
        "modes": total(7, 7, 0),
        "with_buffer": total(9, 1, 1),
        "without_buffer": total(9, 1, 0),
        "set_shape": total(7, 9, 0),
        "shape_failed": total(7, 9) - total(7, 9, 0),
        "stages": stages,
        "locks": roles,
        "flushes": {"requests": total(7, 10), "success": total(7, 10, 0)},
        "metal_opens": server["metal_opens"],
        "render_queues": server["render_queues"],
        "rejected_present": server["rejected"],
        "caller": caller["sample"],
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    print(json.dumps(verify(parser.parse_args().folder), indent=2))
