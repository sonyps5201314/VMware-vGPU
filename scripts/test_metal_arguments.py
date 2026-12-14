"""复核原版参数缓冲、动态矩阵、实例绘制和旧版本的失败证据。"""

import json
import re
import unittest
from pathlib import Path

from PIL import Image
from prepare_tahoe import digest
from tahoe_device_queues import verify as verify_dual
from tahoe_drawable import comparison
from tahoe_isolation import verify as verify_isolation
from tahoe_metal import counters
from verify_deferred_metal import verify as hotplug
from verify_display_transactions import verify as transactions
from verify_metalcpp_triangle import reference, verify

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/argument-buffers"
PRIMARY = BASE / "primary"
STATIC = "02-argbuffers"
MOVING = "03-animation"
INSTANCED = "04-instancing"


def read(path):
    return json.loads(path.read_bytes())


class MetalArguments(unittest.TestCase):
    def test_rechecked_limits_and_large_layers(self):
        root = BASE / "recheck"
        service = read(root / "stopped.json")
        primary = read(PRIMARY / "stopped.json")
        self.assertTrue(service["clean_checkout"])
        self.assertEqual(service["binaries"], primary["binaries"])
        self.assertEqual(service["queue_execution"], verify_dual(root, service))
        self.assertEqual(service["isolation_results"], verify_isolation(root, service))
        root = BASE / "drawable"
        report = read(root / "passed.json")
        self.assertTrue(report["clean_checkout"])
        self.assertEqual(report["host_sha256"], primary["host_binary_sha256"])
        display = report["display"]
        for kind in ("provider", "host"):
            self.assertEqual(display[kind + "_sha256"], digest(root / (kind + ".txt")))
            self.assertEqual(
                display["drain"][kind + "_sha256"], digest(root / "drain" / (kind + ".txt"))
            )
        for case in display["cases"]:
            self.assertEqual(digest(root / case["name"] / "client.txt"), case["client_sha256"])
        images = [f for case in display["cases"][:-1] for f in case["screen"]["frames"]]
        self.assertEqual(len(images), 24)
        self.assertEqual(sum(f["pixels"] for f in images), 16329438)
        last = display["cases"][-1]
        self.assertEqual((last["requests"], last["blocks"]), (238, 448))
        self.assertEqual(
            comparison(last["verification"]["frames"]), last["verification"]["comparison"]
        )
        self.assertEqual(display["drain"]["stop"]["sessions"], 2)

    def test_unchanged_program_failed_before_layout_support(self):
        old = BASE / "before" / STATIC
        state = read(PRIMARY / "stopped.json")
        self.assertEqual(
            read(old / "build.json")["binary"], state["argument_samples"][STATIC]["binary"]
        )
        self.assertEqual(
            counters(old / "client.txt", "METAL_ABORT"), {"completed": 0, "errors": 92}
        )
        with Image.open(old / "frame.png") as im, self.assertRaises(ValueError):
            reference(im)
        first = read(BASE / "online" / STATIC / "verification.json")
        simple = read(BASE / "online/verification.json")
        self.assertEqual(first["bgra_sha256"], simple["bgra_sha256"])

    def test_layer_slots(self):
        trial = BASE / "first" / MOVING
        self.assertFalse(read(trial.parent / "stopped.json")["clean_checkout"])
        text = (trial / "client.txt").read_bytes()
        attempts = re.findall(rb"^LAYER_SURFACE id=(\d+) ", text, re.MULTILINE)
        copies = re.findall(rb"^LAYER_COPY surface=(\d+) ", text, re.MULTILINE)
        self.assertGreater(len(attempts), len(set(attempts)))
        self.assertEqual(len(set(attempts) - set(copies)), 1)
        live = verify(BASE / "online", MOVING)
        self.assertEqual(live["host"]["buffers"], 9)
        self.assertEqual(live["host"]["textures"], 3)

    def test_real_primary_apps(self):
        service = read(PRIMARY / "stopped.json")
        self.assertEqual(service["stop"]["sessions"], 10)
        self.assertEqual(service["queue_execution"], verify_dual(PRIMARY, service))
        self.assertEqual(service["isolation_results"], verify_isolation(PRIMARY, service))
        self.assertEqual(
            read(PRIMARY / "summary.json"),
            {"notification": hotplug(PRIMARY), "display": transactions(PRIMARY)},
        )
        self.assertEqual(service["main_device"], service["node"]["IORegistryEntryID"])
        self.assertEqual(read(PRIMARY / "after.json")["boot"], service["boot"])
        self.assertEqual(read(PRIMARY / "diagnostics.json")["reports"], {"system": [], "user": []})
        reference_draw = verify(PRIMARY)
        for name in (STATIC, MOVING, INSTANCED):
            app = service["argument_samples"][name]
            earlier = BASE / ("index-before" if name == INSTANCED else "first") / name
            self.assertEqual(app["binary"], read(earlier / "build.json")["binary"])
            data = verify(PRIMARY, name)
            self.assertEqual(
                json.loads(json.dumps(data)), read(PRIMARY / name / "verification.json")
            )
            self.assertNotEqual(str(app["pid"]), service["window_server"])
            draws = data["host"]["draws"]
            if name == STATIC:
                self.assertEqual(reference_draw["bgra_sha256"], data["bgra_sha256"])
            else:
                self.assertEqual(len({s["rgb_sha256"] for s in data["samples"]}), 3)
            if name == INSTANCED:
                self.assertEqual(data["geometry"]["instances"], 32 * draws)
            else:
                self.assertEqual(data["arguments"]["references"], 2 * draws)

    def test_failure_cleanup_and_previous_indexed_draw(self):
        old = (BASE / "index-before" / INSTANCED / "client.txt").read_text(encoding="utf8")
        self.assertIn("METAL_UNSUPPORTED", old)
        self.assertIn("远程设备资源释放", old)
        line = PRIMARY / "local.txt"
        self.assertEqual(counters(line, "QUEUE_LOST_WRITE"), {"bytes": 16})
        self.assertNotIn("远程设备资源释放", line.read_text(encoding="utf8"))
        self.assertEqual(counters(line, "METAL_ABORT"), {"completed": 1, "errors": 1})
