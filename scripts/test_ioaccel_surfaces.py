"""用三轮独立启动的 WindowServer 记录检验区域和写锁到刷新的实际进展。"""

import json
import unittest
from pathlib import Path

from tahoe_catalog import SYSTEM_MODES, validate_access
from verify_ioaccel_surfaces import verify

ROOT = Path(__file__).resolve().parents[1] / "evidence/2026-12-14"


class DisplaySurfaceTests(unittest.TestCase):
    def test_display_flush_and_metal_reporting(self):
        root = ROOT / "ioaccel-flush"
        info = verify(root)
        self.assertEqual(info, json.loads((root / "surfaces.json").read_bytes()))
        writes = info["locks"]["write"]
        self.assertEqual(writes["acquired"], writes["released"])
        self.assertEqual(info["flushes"]["requests"], writes["released"])
        self.assertEqual(info["flushes"]["success"], writes["released"])
        self.assertGreater(writes["released"], 0)
        self.assertFalse(info["metal_opens"] or info["render_queues"])
        active = json.loads((root / "profiler.json").read_bytes())
        after = json.loads((root / "profiler-after.json").read_bytes())
        self.assertEqual(active["before"], active["after"])
        self.assertEqual(active["boot"], after["boot"])
        self.assertEqual(active["before"][0]["IORegistryEntryID"], info["entry"])
        self.assertFalse(after["after"])
        (device,) = active["displays"]["SPDisplaysDataType"]
        (inactive,) = after["displays"]["SPDisplaysDataType"]
        self.assertEqual(device["spdisplays_metal"], "spdisplays_supported")
        self.assertNotIn("spdisplays_metal", inactive)
        self.assertEqual(device["spdisplays_device-id"], inactive["spdisplays_device-id"])

    def test_shape_and_lock_boundaries(self):
        old = verify(ROOT / "ioaccel-surface")
        ref = verify(ROOT / "ioaccel-reference")
        self.assertEqual(old["set_shape"], 0)
        self.assertGreater(old["shape_failed"], 0)
        self.assertEqual(ref["shape_failed"], 0)
        self.assertGreater(ref["set_shape"], 0)
        self.assertEqual(ref["locks"]["write"]["acquired"], ref["locks"]["write"]["released"])
        self.assertEqual(ref["locks"]["write"]["released"], ref["flushes"]["requests"])
        self.assertEqual(ref["flushes"]["success"], 0)
        self.assertFalse(ref["render_queues"])

    def test_access_modes_are_separate(self):
        data = json.loads((ROOT / "ioaccel-reference" / "caller" / "observed.json").read_bytes())
        sample = data["access"]["before_close"]
        record = next(r for r in sample["rows"] if r["kind"] == 10)
        self.assertEqual((record["key"], record["result"]), (1, 0xE00002E2))
        sample["mode"] = SYSTEM_MODES["serve-pipe"]
        with self.assertRaises(ValueError):
            validate_access(sample, sample["entry"], sample["mode"])
        sample["mode"] = SYSTEM_MODES["serve-surfaces"]
        record["result"] = 0
        with self.assertRaises(ValueError):
            validate_access(sample, sample["entry"], sample["mode"])


if __name__ == "__main__":
    unittest.main()
