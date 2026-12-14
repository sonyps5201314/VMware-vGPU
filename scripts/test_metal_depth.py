"""重放实机深度、托管缓冲、原版应用和窗口遮挡的证据。"""

import json
import re
import unittest
from pathlib import Path

import tahoe_depth
from PIL import Image
from tahoe_device_queues import verify as queues
from tahoe_drawable import comparison
from tahoe_isolation import verify as isolation
from verify_deferred_metal import verify as notification
from verify_display_transactions import verify as transactions
from verify_metalcpp_triangle import depth_frame, depth_reference, depth_stats, verify

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/depth"
PRIMARY = BASE / "primary"
ONLINE = BASE / "online"
PERSPECTIVE = "05-perspective"
LIGHTING = "06-lighting"


def read(path):
    return json.loads(path.read_bytes())


class MetalDepth(unittest.TestCase):
    def test_control_apps(self):
        for root in (ONLINE, PRIMARY):
            run = read(root / "stopped.json")
            self.assertTrue(run["clean_checkout"])
            result = tahoe_depth.verify(root, run)
            self.assertEqual(run["depth_execution"], result)
            self.assertEqual(result["order"]["checked"], 393216)
            self.assertEqual(result["bulk"]["checked"], 3145728)
            self.assertEqual(run["boot"], read(root / "after.json")["boot"])
            self.assertEqual(run["window_server"], run["ws_after"])

    def test_unsupported_then_unbound(self):
        path = BASE / "before" / PERSPECTIVE
        self.assertIn(
            b"function buildShaders, file 05-perspective.cpp, line 450",
            (path / "client.txt").read_bytes(),
        )
        failed = BASE / "state-missing"
        host = (failed / "host.txt").read_bytes().splitlines()
        rows = [r.split(b" ", 2)[2] for r in host if r.startswith(b"MUX_TRACE slot=1 ")]
        self.assertTrue(any(r.startswith(b"METAL_DEPTH textures=1 states=0 ") for r in rows))
        with self.assertRaisesRegex(ValueError, "深度测试"):
            depth_stats(rows, {"textures": 4, "buffers": 11}, 134, 512, False)

    def test_occluded_and_modified(self):
        bad = BASE / "occluded/06-lighting-full"
        copies = re.findall(
            rb"^LAYER_COPY surface=(\d+) bytes=4194304 sha256=([0-9a-f]{64})$",
            (bad / "client.txt").read_bytes(),
            re.MULTILINE,
        )
        self.assertEqual(len(copies), 111)
        with Image.open(bad / "frame.png") as image, self.assertRaisesRegex(ValueError, "遮挡"):
            depth_frame(image, copies)
        with Image.open(PRIMARY / LIGHTING / "frame.png") as image:
            step = read(PRIMARY / LIGHTING / "verification.json")["rotation_step"]
            with self.assertRaisesRegex(ValueError, "CPU"):
                depth_reference(image, step + 10, True)

    def test_real_applications(self):
        state = read(PRIMARY / "stopped.json")
        base = read(ONLINE / "stopped.json")
        self.assertEqual(state["binaries"], base["binaries"])
        self.assertEqual(state["host_binary_sha256"], base["host_binary_sha256"])
        for app in ["01-primitive", *state["argument_samples"]]:
            path = PRIMARY if app == "01-primitive" else PRIMARY / app
            proof = verify(PRIMARY, app)
            self.assertEqual(json.loads(json.dumps(proof)), read(path / "verification.json"))
            if app in (PERSPECTIVE, LIGHTING):
                old = BASE / ("before" if app == PERSPECTIVE else "occluded") / app
                binary = state["argument_samples"][app]["binary"]
                self.assertEqual(binary, read(old / "build.json")["binary"])
                self.assertEqual(binary, base["argument_samples"][app]["binary"])
                online = verify(ONLINE, app)
                self.assertEqual(json.loads(json.dumps(online)), read(ONLINE / app / "cpu.json"))
                self.assertEqual(len(proof["samples"]), 3)
                self.assertEqual(proof["host"]["submits"], proof["depth"]["writes"])

    def test_primary(self):
        run = read(PRIMARY / "stopped.json")
        self.assertEqual(run["stop"]["sessions"], 14)
        self.assertEqual(run["main_device"], run["node"]["IORegistryEntryID"])
        self.assertEqual(run["queue_execution"], queues(PRIMARY, run))
        self.assertEqual(run["isolation_results"], isolation(PRIMARY, run))
        self.assertEqual(
            {"notification": notification(PRIMARY), "display": transactions(PRIMARY)},
            read(PRIMARY / "summary.json"),
        )
        self.assertEqual(read(PRIMARY / "diagnostics.json")["reports"], {"system": [], "user": []})

    def test_readback(self):
        report = read(BASE / "drawable/passed.json")
        self.assertEqual(
            report["host_sha256"], read(PRIMARY / "stopped.json")["host_binary_sha256"]
        )
        cases = report["display"]["cases"]
        screens = [f for case in cases[:-1] for f in case["screen"]["frames"]]
        self.assertEqual(len(screens), 24)
        self.assertEqual(sum(f["pixels"] for f in screens), 16329438)
        result = cases[-1]["verification"]
        self.assertEqual(result["comparison"], comparison(result["frames"]))


if __name__ == "__main__":
    unittest.main()
