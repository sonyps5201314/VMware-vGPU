"""实测系统默认设备的深度附件读写和大缓冲区边界。"""

import re

from prepare_tahoe import ROOT, check, digest
from tahoe_metal import counters
from tahoe_multiplex import fields
from verify_metalcpp_triangle import queue_records

PROBES = {"order": "DepthOrder.m", "bulk": "LargeBuffer.m"}


def exercise(g, s, base, folder, renew):
    result = {}
    for name, source in PROBES.items():
        renew()
        local = ROOT / "guest-metal" / source
        exe = base + "/" + name
        s.put(str(local), exe + ".m")
        sha = g.read("/usr/bin/shasum", "-a", "256", exe + ".m").split()[0]
        check(sha == digest(local), "测试程序源文件传输不符")
        g.read(
            "/usr/bin/xcrun",
            "clang",
            "-arch",
            "x86_64",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fobjc-arc",
            "-framework",
            "Foundation",
            "-framework",
            "Metal",
            "-framework",
            "IOSurface",
            exe + ".m",
            "-o",
            exe,
        )
        binary = g.read("/usr/bin/shasum", "-a", "256", exe).split()[0]
        rc, out, err = g.execute([exe], allow_failure=True, timeout=36)
        path = folder / (name + ".txt")
        path.write_bytes((out + err).encode())
        check(rc == 0, f"{name} 失败，返回值 {rc}")
        result[name] = {"status": rc, "source": sha, "binary": binary, "log": digest(path)}
        renew()
    return result


def verify(folder, run):
    result = {}
    host = (folder / "host.txt").read_bytes()
    check(
        digest(folder / "host.txt") == run["host_sha256"]
        and digest(folder / "provider.txt") == run["provider_sha256"],
        "服务端记录摘要不符",
    )
    for name, source in PROBES.items():
        item = run["depth_client"][name]
        path = folder / (name + ".txt")
        check(
            item["status"] == 0
            and digest(path) == item["log"]
            and item["source"] == digest(ROOT / "guest-metal" / source)
            and re.fullmatch("[a-f0-9]{64}", item["binary"]),
            "测试程序或记录不符",
        )
        order = name == "order"
        app = counters(path, "DEPTH_APP" if order else "BULK_APP")
        entry = run["node"]["IORegistryEntryID"]
        check(
            app["entry"] == entry == run["active"]["default"]["id"]
            and counters(path, "METAL_POOLED")["entry"] == entry,
            "测试设备不一致",
        )
        slot = queue_records(folder, run, app["pid"])["slot"]
        prefix = f"MUX_TRACE slot={slot} ".encode()

        def rows(tag, prefix=prefix):
            return [
                fields(line[len(prefix) :], tag)
                for line in host.splitlines()
                if line.startswith(prefix + tag + b" ")
            ]

        (gpu,) = rows(b"RGFX07")
        client = counters(path, "METAL_SERVICE")
        count = 12 if order else 3
        size = 1572864 if order else 1714120
        check(
            client["commands"]
            == gpu["submits"]
            == counters(path, "METAL_EXIT_CLOSE")["commands"]
            == count
            and client["readback"] == gpu["readback"] == size
            and client["upload"] == gpu["upload"] == (0 if order else size)
            and client["created"] == client["released"] == (21 if order else 10)
            and client["gpu_ns"] == gpu["gpu_ns"] > 0
            and gpu["draws"] == gpu["clears"] == (12 if order else 0)
            and counters(path, "LAYER_READS")
            == {"blocks": 12 if order else 5, "bytes": size, "chunk": 524288},
            "深度或大缓冲提交、回读与释放不匹配",
        )
        lines = path.read_bytes().splitlines()
        transfers = [
            fields(x, b"LAYER_TRANSFER") for x in lines if x.startswith(b"LAYER_TRANSFER ")
        ]
        check(
            [(r["index"], r["op"], r["requests"], r["bytes"]) for r in transfers]
            == (
                [(i, 9, 1, 131072) for i in range(12)]
                if order
                else [(0, 9, 1, 1048576), (1, 4, 2, 600004), (2, 4, 1, 65540)]
            ),
            "回读协议、分块或长度不符",
        )
        if order:
            red, blue, green = 0xFFFF0000, 0xFF0000FF, 0xFF00FF00
            checks = [fields(x, b"DEPTH_CHECK") for x in lines if x.startswith(b"DEPTH_CHECK ")]
            check(
                checks
                == [
                    {
                        "format": fmt,
                        "case": i,
                        "expected": color,
                        "center": color,
                        "checked": 32768,
                        "errors": 0,
                    }
                    for fmt in (250, 252)
                    for i, color in enumerate((red, blue, blue, red, green, blue))
                ]
                and rows(b"METAL_DEPTH")
                == [
                    {
                        "textures": 2,
                        "states": 6,
                        "passes": 12,
                        "clears": 10,
                        "stores": 2,
                        "less": 10,
                        "writes": 10,
                        "back": 0,
                        "ccw": 0,
                    }
                ]
                and [r["format"] for r in rows(b"DEPTH_PIPELINE")] == [250, 252]
                and [(r["compare"], r["write"]) for r in rows(b"DEPTH_STATE")]
                == [(1, 1), (1, 0), (7, 1)] * 2,
                "深度写入、清除、跨帧保留或遮挡检查不符",
            )
        else:
            checks = [fields(x, b"BULK_CHECK") for x in lines if x.startswith(b"BULK_CHECK ")]
            check(
                app["max"] == 1048576
                and checks
                == [
                    {"case": i, "source": a, "target": b, "bytes": n, "checked": 1048576}
                    for i, (a, b, n) in enumerate(
                        ((0, 0, 1048576), (12, 256, 600004), (8, 0, 65540))
                    )
                ]
                and rows(b"METAL_BULK") == [{"buffers": 2, "uploads": 28, "bytes": size}]
                and [(r["slot"], r["bytes"], r["options"]) for r in rows(b"METAL_BULK_BUFFER")]
                == [(0, 1048576, 0), (1, 1048576, 0)],
                "大缓冲区整块、局部或边界检查不符",
            )
        result[name] = {
            "pid": app["pid"],
            "slot": slot,
            "checked": sum(r["checked"] for r in checks),
            "host": gpu,
        }
    check(result["bulk"]["slot"] != result["order"]["slot"], "测试程序未取得独立的会话")
    return result
