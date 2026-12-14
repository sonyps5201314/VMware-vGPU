"""对照启动发布、正式匹配、观察进程提交和撤销。"""

import json
import unittest
from pathlib import Path

from verify_deferred_metal import same_device, verify, verify_hot
from verify_metalcpp_triangle import verify as apple

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14"


def read(p):
    return json.loads(p.read_bytes())


class DeferredTests(unittest.TestCase):
    def test_early_application_and_display_match(self):
        for key in ("deferred-first", "deferred"):
            folder = BASE / key
            result = verify(folder)
            data = read(folder / "stopped.json")
            self.assertEqual(result["client"]["host"]["submits"], 3)
            self.assertEqual(result["client"]["host"]["readback"], 49152)
            self.assertEqual(result["client"]["host"]["upload"], 49152)
            self.assertNotEqual(result["client"]["pid"], result["window_server"])
            self.assertEqual(result["entry"], data["active"]["displays"][0]["gpu"]["id"])
            self.assertFalse(data["initial"]["devices"])
            self.assertFalse(data["initial"]["default"])
            self.assertFalse(data["initial"]["displays"][0]["gpu"])
            self.assertNotEqual(data["active"]["pid"], data["initial"]["pid"])

    def test_bad_activation_identity_fails(self):
        d = read(BASE / "deferred/stopped.json")
        with self.assertRaises(ValueError):
            same_device(d["node"], d["node"])
        with self.assertRaises(ValueError):
            same_device(d["display_node"], d["node"] | {"IORegistryEntryID": 0})
        with self.assertRaises(ValueError):
            same_device(d["display_node"], d["node"] | {"JKMetalBackend": 0})

    def test_same_process_notified_and_withdrawn(self):
        d = read(BASE / "deferred/report.json")
        entry = d["diagnosis"]["current"]
        samples = [d[k] for k in ("before", "published", "still_active", "after")]
        self.assertEqual(len({sample["pid"] for sample in samples}), 1)
        self.assertEqual([len(s["devices"]) for s in samples], [0, 1, 1, 0])
        self.assertEqual([s["default"]["id"] for s in samples[1:3]], [entry, entry])
        self.assertEqual(
            [
                e["event"]
                for e in samples[-1]["events"]
                if e["id"] == entry and e["event"].startswith("MTL")
            ],
            ["MTLDeviceWasAdded", "MTLDeviceWasRemoved"],
        )

    def test_online_registration_order(self):
        for mode in ("stage", "rematch"):
            self.assertEqual(verify_hot(BASE / "deferred" / mode)["host"]["submits"], 3)

    def test_vix_and_diagnostics(self):
        ok = BASE / "deferred"
        self.assertGreater(apple(ok)["host"]["draws"], 2)
        diags = read(ok / "diagnostics.json")
        self.assertEqual(diags["boot"], read(ok / "stopped.json")["boot"])
        self.assertEqual(diags["reports"], {"system": [], "user": []})
        prior = BASE / "deferred-first"
        self.assertNotEqual(read(prior / "vix.json")["window"]["bounds"]["width"], 512)
        with self.assertRaisesRegex(ValueError, "三角形插值或背景不符"):
            apple(prior)


if __name__ == "__main__":
    unittest.main()
