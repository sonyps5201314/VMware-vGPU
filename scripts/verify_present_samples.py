"""把原版 present_probe 的动态 VIX 采样与实际 IOSurface 回读关联。"""

import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path

from PIL import Image
from prepare_tahoe import check, digest
from tahoe_metal import REV, UPSTREAM, counters
from tahoe_multiplex import fields


def read(path):
    return json.loads(path.read_bytes())


def sha(payload):
    return hashlib.sha256(payload).hexdigest()


def verify(folder):
    run = read(folder / "stopped.json")
    meta = read(folder / "present.json")
    log = folder / "present-client.txt"
    output = folder / "present-output.txt"
    host, provider = folder / "host.txt", folder / "provider.txt"
    source = subprocess.check_output(
        ["git", "show", REV + ":guest/bundle/tools/present_probe.m"], cwd=UPSTREAM
    )
    check(
        meta["revision"] == REV
        and sha(source) == meta["sha256"]
        and meta["rc"] == 0
        and not meta["error"]
        and meta["args"] == ["-w", "640x480", "-t", "6", "-f", "24", "-v", "2"]
        and run["boot"] == run["boot_after"] == meta["boot"]
        and run["window_server"] == run["ws_after"]
        and run["clean_checkout"]
        and run["removed"]
        and run["withdrawn"]
        and run["launchd"]["removed"]
        and not run["nodes"]
        and not run["clients"]
        and digest(log) == meta["log"]
        and digest(output) == meta["out"]
        and digest(host) == run["host_sha256"]
        and digest(provider) == run["provider_sha256"],
        "上游程序、服务或采集来源不一致",
    )
    window = meta["window"]
    check(
        meta["initial"]["pid"] == window["pid"] != int(run["window_server"])
        and meta["initial"]["window_id"] == window["window_id"]
        and counters(log, "METAL_POOLED")["entry"] == run["node"]["IORegistryEntryID"],
        "窗口或设备归属不符",
    )
    peers = [
        fields(x, b"SYSTEM_QUEUE")
        for x in provider.read_bytes().splitlines()
        if x.startswith(b"SYSTEM_QUEUE ")
    ]
    (slot,) = [r["slot"] for r in peers if r["client"] == window["pid"]]
    prefix = f"MUX_TRACE slot={slot} ".encode()
    (stats,) = [
        fields(x[len(prefix) :], b"RGFX07")
        for x in host.read_bytes().splitlines()
        if x.startswith(prefix + b"RGFX07 ")
    ]
    service = counters(log, "METAL_SERVICE")
    data = log.read_bytes()
    copies = re.findall(
        rb"^LAYER_COPY surface=\d+ bytes=1228800 sha256=([0-9a-f]{64})$", data, re.MULTILINE
    )
    transfers = [
        fields(x, b"LAYER_TRANSFER") for x in data.splitlines() if x.startswith(b"LAYER_TRANSFER ")
    ]
    n = len(copies)
    check(
        n == stats["submits"] == stats["clears"] == service["commands"] == len(transfers) > 0
        and stats["draws"] == 0
        and stats["gpu_ns"] == service["gpu_ns"] > 0
        and stats["readback"] == service["readback"] == 1228800 * n
        and service["created"] == service["released"]
        and counters(log, "METAL_EXIT_CLOSE")["commands"] == n
        and all(
            (r["index"], r["op"], r["requests"], r["bytes"]) == (i, 9, 1, 1228800)
            for i, r in enumerate(transfers)
        ),
        "GPU 清屏、回读或退出计数不符",
    )
    x, y, w, h = (int(window["bounds"][k]) for k in ("x", "y", "width", "height"))
    check((w, h) == (640, 512) and len(meta["samples"]) == 6, "窗口尺寸或采样数异常")
    last = -1
    moment = 0
    evidence = []
    for row in meta["samples"]:
        time = row["time"]
        rgb = bytes(row["rgb"])
        target = sha(bytes([rgb[2], rgb[1], rgb[0], 255]) * (640 * 480))
        ids = [i for i, copy in enumerate(copies) if copy.decode() == target]
        valid = [i for i in ids if i > last]
        check(valid and time > moment and target == row["frame"], "无法按时间顺序关联回读与 VIX")
        last, moment = valid[0], time
        check(
            row["bounds"] == [x + 12, y + 44, x + w - 12, y + h - 12]
            and row["inner_bounds"] == [x + 64, y + 80, x + w - 64, y + h - 48],
            "采样越过窗口",
        )
        name = row["image"]
        check(re.fullmatch(r"vix-\d+\.\d+\.png", name) is not None, "缺少采样图")
        with (
            Image.open(folder / name) as core,
            Image.open(folder / name.replace("vix-", "outer-")) as outer,
        ):
            check(
                core.mode == outer.mode == "RGB"
                and core.size == (512, 384)
                and outer.size == (616, 456)
                and core.tobytes() == rgb * (512 * 384)
                and sha(core.tobytes()) == row["hash"]
                and outer.crop((52, 36, 564, 420)).tobytes() == core.tobytes(),
                "VIX 中央区域与对应回读有差异",
            )
            colors = outer.getcolors(616 * 456)
            same = sum(count for count, color in colors if bytes(color) == rgb)
            evidence.append(
                {
                    "time": time,
                    "rgb": row["rgb"],
                    "possible_copies": ids,
                    "outer_mismatch": 616 * 456 - same,
                    "outer_sha256": sha(outer.tobytes()),
                }
            )
    check(
        len({tuple(r["rgb"]) for r in evidence}) == len(evidence), "六次采样没有分别取得不同的内容"
    )
    counters_line = fields(output.read_bytes().splitlines()[0], b"present_probe:")
    return {
        "pid": window["pid"],
        "slot": slot,
        "clears": n,
        "samples": evidence,
        "callbacks": {k: counters_line[k] for k in ("presented", "dropped", "unanswered")},
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    print(json.dumps(verify(parser.parse_args().folder), indent=2))
