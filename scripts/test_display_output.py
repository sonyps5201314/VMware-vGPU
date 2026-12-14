"""主屏输出、真实颜色提交和普通回读的实机对照及反例。"""

import json
import shutil
import tempfile
import unittest
from pathlib import Path

import tahoe_core_animation as ca
from PIL import Image
from prepare_tahoe import digest
from tahoe_depth import verify_view
from tahoe_device_queues import verify as queues
from verify_deferred_metal import verify as hotplug
from verify_display_transactions import verify as transactions
from verify_metalcpp_triangle import verify as primitive

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/display-output"


def load(path):
    return json.loads(path.read_bytes())


class Output(unittest.TestCase):
    def test_installed_version(self):
        state = load(BASE / "driver/passed.json")
        current = load(BASE / "online/stopped.json")["driver"]
        self.assertEqual(state["build"], current["package"])
        self.assertEqual(state["build"]["uuid"], current["disk"])
        self.assertEqual(current["aux"], current["loaded"])
        self.assertEqual(current["loaded"], current["disk"])
        self.assertIn(
            "JK_OUTPUT paired=1 reset=1 bounds=1", load(BASE / "driver/build.json")["checks"]
        )

    def test_default_path(self):
        case = BASE / "online"
        run = load(case / "stopped.json")
        proof = ca.verify(case, run)
        self.assertNotIn("output", proof)
        self.assertEqual(load(case / "animation/verified.json"), proof)
        self.assertEqual(proof["pixels"], 10368000)
        self.assertEqual(queues(case, run), run["queue_execution"])
        self.assertEqual(verify_view(case, run), run["view_execution"])
        self.assertEqual(load(case / "verification.json"), json.loads(json.dumps(primitive(case))))
        self.assertTrue(run["clean_checkout"] and not run["display_output"])
        self.assertNotIn("OUTPUT_TABLE", (case / "host.txt").read_text("utf8"))

    def test_fullscreen(self):
        folder = BASE / "initial-primary"
        run = load(folder / "stopped.json")
        proof = ca.verify(folder, run)
        self.assertEqual(proof, load(folder / "animation/verified.json"))
        self.assertTrue(hotplug(folder)["entry"] == run["main_device"])
        self.assertEqual(queues(folder, run), run["queue_execution"])
        self.assertEqual(transactions(folder)["render_queues"], [])
        self.assertEqual(proof["output"]["window_server"], int(run["window_server"]))
        self.assertEqual(proof["pixels"], 2059 * 1372 * 5)
        self.assertEqual(proof["host"]["readback"], 8448 * 1372 * 5)
        self.assertEqual([r["pitch"] for r in proof["output"]["frames"]], [8448] * 5)

    def test_reject_unrelated_display(self):
        folder = BASE / "initial-primary"
        run = load(folder / "stopped.json")
        with tempfile.TemporaryDirectory() as temp:
            d = Path(temp)
            shutil.copytree(folder, d, dirs_exist_ok=True)
            path = d / "host.txt"
            raw = path.read_bytes()
            changed = raw.replace(b"owner=203 ", b"owner=204 ")
            self.assertNotEqual(raw, changed)
            path.write_bytes(changed)
            with self.assertRaises(ValueError):
                ca.verify(d, run | {"host_sha256": digest(path)})
            path.write_bytes(raw)
            frame = d / "animation/3.png"
            with Image.open(frame) as opened:
                image = opened.convert("RGB")
            self.assertEqual(image.size, (2059, 1372))
            image.putpixel((2058, 1371), (0, 0, 0))
            image.save(frame)
            with self.assertRaisesRegex(ValueError, "VIX"):
                ca.verify(d, run)

    def test_ordinary_clients_are_not_display_requests(self):
        folder = BASE / "release-online"
        run = load(folder / "stopped.json")
        self.assertFalse(run["display_output"])
        self.assertNotIn(b"OUTPUT_CONTROL ", (folder / "host.txt").read_bytes())
        self.assertEqual(queues(folder, run), run["queue_execution"])
        self.assertEqual(verify_view(folder, run), run["view_execution"])
        self.assertEqual(ca.verify(folder, run), load(folder / "animation/verified.json"))
        self.assertEqual(
            json.loads(json.dumps(primitive(folder))), load(folder / "verification.json")
        )

    def test_primary_control_precedes_two_clients(self):
        folder = BASE / "shared"
        run = load(folder / "stopped.json")
        self.assertEqual(run["binaries"], load(BASE / "release-online/stopped.json")["binaries"])
        self.assertTrue(run["clean_checkout"] and hotplug(folder)["entry"] == run["main_device"])
        self.assertEqual(queues(folder, run), run["queue_execution"])
        first = ca.verify(folder, run)
        second = ca.verify(folder, run, repeat=True)
        ca.verify_reuse(first, second)
        self.assertEqual(first, load(folder / "animation/verified.json"))
        self.assertEqual(second, load(folder / "repeat/verified.json"))
        self.assertEqual(first["output"]["window_server"], int(run["window_server"]))
        self.assertEqual(first["pixels"] + second["pixels"], 28249480)
        activity = transactions(folder)
        self.assertEqual(activity["metal_opens"], 0)
        self.assertEqual(activity["render_queues"], [])
        for bad in (first | {"pid": second["pid"]}, first | {"queue": second["queue"]}):
            with self.assertRaises(ValueError):
                ca.verify_reuse(bad, second)
        with tempfile.TemporaryDirectory() as temp:
            d = Path(temp)
            shutil.copytree(folder, d, dirs_exist_ok=True)
            path = d / "provider.txt"
            raw = path.read_bytes()
            lines = raw.splitlines(keepends=True)
            late = b"".join(t for t in lines if not t.startswith(b"OUTPUT_READY ")) + b"".join(
                t for t in lines if t.startswith(b"OUTPUT_READY ")
            )
            self.assertNotEqual(raw, late)
            path.write_bytes(late)
            with self.assertRaisesRegex(ValueError, "独立的显示回执"):
                ca.verify(d, run | {"provider_sha256": digest(path)})
