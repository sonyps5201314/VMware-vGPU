"""重放真实会话中错误回调、原设备继续使用、同槽位复用和主屏绘制。"""

import json
import shutil
import tempfile
import unittest
from pathlib import Path

from prepare_tahoe import digest
from tahoe_boot_display import verify as verify_boot
from tahoe_device_queues import verify as queues
from tahoe_isolation import verify
from tahoe_surface_mix import verify as surface
from verify_deferred_metal import same_device
from verify_deferred_metal import verify as hotplug
from verify_display_transactions import verify as transactions
from verify_metalcpp_triangle import verify as triangle

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/queue-isolation"


def read(path):
    return json.loads(path.read_bytes())


class TestIsolation(unittest.TestCase):
    def test_error_callbacks_and_surviving_queue(self):
        for key in ("", "extended", "apple", "desktop"):
            folder = BASE / key
            state = read(folder / "stopped.json")
            result = verify(folder, state)
            self.assertEqual(result, state["isolation_results"])
            self.assertEqual(result["line"]["end"]["frames"], result["line"]["host"]["seq"] + 1)
            self.assertEqual(result["reuse"]["host"]["readback"], 135168)
            self.assertEqual(result["hold"]["host"]["readback"], 135168)
            self.assertTrue(state["withdrawn"] and state["removed"] and state["launchd"]["removed"])
            self.assertFalse(state["clients"] or state["nodes"])
            if key:
                self.assertEqual(result["local"]["host"]["cancelled"], 1)
                self.assertEqual(result["hold"]["end"]["after_cancel"], 36)
                self.assertEqual(result["reuse"]["end"]["after_cancel"], 37)
            if key in ("", "extended", "desktop"):
                self.assertEqual(queues(folder, state), state["queue_execution"])

    def test_changed_error_evidence_is_rejected(self):
        source = BASE / "extended"
        with tempfile.TemporaryDirectory() as dst:
            folder = Path(dst)
            for f in source.glob("*.txt"):
                shutil.copyfile(f, folder / f.name)
            for name, before, after in [
                ("line", b"callbacks=1", b"callbacks=0"),
                ("local", b"same=1", b"same=0"),
                ("reuse", b"commands=37", b"commands=36"),
                ("hold", b"bytes=135168", b"bytes=0"),
            ]:
                state = read(source / "stopped.json")
                path = folder / (name + ".txt")
                original = path.read_bytes()
                self.assertIn(before, original)
                path.write_bytes(original.replace(before, after, 1))
                state["isolation"]["clients"][name]["sha256"] = digest(path)
                with self.assertRaises(ValueError):
                    verify(folder, state)
                path.write_bytes(original)

    def test_renewal_precedes_backend_activation(self):
        early = read(BASE / "early-activation/observed.json")
        self.assertTrue(early["display_node"]["MetalPluginName"])
        for key in ("primary", "desktop"):
            folder = BASE / key
            state = read(folder / ("observed.json" if key == "primary" else "stopped.json"))
            self.assertEqual(verify_boot(folder / "boot"), state["boot_study"])
            self.assertEqual(
                same_device(state["display_node"], state["node"]), state["boot_study"]["entry"]
            )
            self.assertEqual(read(folder / "boot/armed.json")["activation_signal"], "ready")
            self.assertEqual(read(folder / "after.json")["boot"], state["boot"])
            self.assertNotEqual(read(folder / "boot/armed.json")["boot"], state["boot"])

    def test_primitive_after_recovery(self):
        missing = read(BASE / "no-window/stopped.json")
        self.assertNotIn("primitive", missing)
        for key in ("apple", "desktop"):
            path = BASE / key
            observed = read(path / "stopped.json")
            result = triangle(path)
            self.assertEqual(json.loads(json.dumps(result)), read(path / "verification.json"))
            self.assertGreater(result["host"]["draws"], 2)
            self.assertEqual(
                observed["primitive"]["binary"], read(BASE.parent / "deferred/build.json")["binary"]
            )
            self.assertNotEqual(str(observed["primitive"]["pid"]), observed["window_server"])
            if key == "desktop":
                self.assertEqual(hotplug(path)["entry"], observed["main_device"])
                self.assertEqual(transactions(path), read(path / "summary.json")["display"])

    def test_triangle_strip_and_original_pixels(self):
        original = read(BASE.parent / "primary-queues/verified.json")
        for key in ("online", "primary"):
            path = BASE / key
            result = surface(path)
            self.assertEqual(result, read(path / "verified.json"))
            self.assertEqual(result["strips"], [{"draws": 5, "vertices": 20, "first_sum": 5}] * 2)
            self.assertEqual(
                [x["rgb"] for x in result["pixels"]], [x["rgb"] for x in original["pixels"]]
            )
            self.assertEqual(result["total_pixels"], 809935)
