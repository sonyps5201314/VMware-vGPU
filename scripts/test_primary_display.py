"""用独立启动的实机记录验证系统设备、显示端口和实际渲染队列的对应关系。"""

import json
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

from tahoe_boot_display import verify as verify_boot
from tahoe_surface_mix import verify

ROOT = Path(__file__).resolve().parents[1] / "evidence/2026-12-14"


def read(path):
    return json.loads(path.read_bytes())


class PrimaryDisplay(unittest.TestCase):
    def test_old_and_shared_gpu_groups(self):
        first = verify_boot(ROOT / "boot-display")
        linked = verify_boot(ROOT / "pci-display")
        self.assertEqual(first["pipe_attempts"], 0)
        self.assertGreater(linked["pipe_attempts"], 0)
        opens = linked["opens"]
        self.assertEqual({r["key"] for r in opens}, {0, 4})
        self.assertTrue(
            all(r["pid"] == linked["ws"]["pid"] and r["result"] == 0xE00002C7 for r in opens)
        )
        route = read(ROOT / "pci-display/service/route.json")["route"]
        self.assertEqual(route["screen"]["entry"], linked["entry"])
        self.assertNotEqual(route["iokit"]["entry"], linked["entry"])
        self.assertEqual(route["current"], 0)

    def test_same_boot_and_metal_selection(self):
        path = ROOT / "primary"
        state = read(path / "observed.json")
        study = verify_boot(path / "boot")
        self.assertEqual(state["boot_study"], study)
        self.assertEqual(state["boot"], read(path / "boot/removed.json")["boot"])
        result = verify(path)
        self.assertEqual(result, read(path / "verified.json"))
        self.assertEqual(result["primary"]["entry"], study["entry"])
        self.assertEqual(result["pci"]["entry"], study["entry"])
        pids = {x["pid"] for x in study["opens"] if x["key"] == 5 and x["result"] == 0}
        self.assertTrue({result["producer"], result["app"]["pid"]} <= pids)
        self.assertNotIn(study["ws"]["pid"], pids)

    def test_boot_evidence_integrity(self):
        with TemporaryDirectory() as root:
            dst = Path(root)
            for key in ("boot.ndjson", "armed.json", "removed.json"):
                (dst / key).write_bytes((ROOT / "primary/boot" / key).read_bytes())
            log = dst / "boot.ndjson"
            log.write_bytes(log.read_bytes().replace(b'"kind":1', b'"kind":2', 1))
            with self.assertRaises(ValueError):
                verify_boot(dst)

    def test_primary_foreground_service(self):
        path = ROOT / "primary-service"
        state = read(path / "stopped.json")
        report = read(path / "report.json")
        study = verify_boot(path / "boot")
        self.assertEqual(study, state["boot_study"])
        self.assertEqual(study["entry"], report["diagnosis"]["current"])
        self.assertEqual(study["entry"], state["main_device"])
        self.assertEqual(study["entry"], report["fresh"]["displays"][0]["gpu"]["id"])
        self.assertNotEqual(state["boot"], read(ROOT / "primary/observed.json")["boot"])
        self.assertFalse(report["published"]["devices"])
        self.assertFalse(report["still_active"]["devices"])
        clients = read(path / "sessions.json")
        self.assertEqual(len(clients), 4)
        self.assertEqual(sum(row["host"]["submits"] for row in clients), 8858)
        self.assertEqual(state["stop"]["sessions"], 5)
        self.assertTrue(state["withdrawn"] and state["removed"] and state["launchd"]["removed"])
        self.assertFalse(state["final"]["devices"] or state["clients"] or state["nodes"])


if __name__ == "__main__":
    unittest.main()
