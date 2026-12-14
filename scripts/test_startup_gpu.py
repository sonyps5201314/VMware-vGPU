"""检验启动插件、跨页明细和不完整历史的判定。"""

import json
import unittest
from pathlib import Path

from tahoe_boot_display import verify as boot
from verify_startup_gpu import check_pages, verify

DATA = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/preinstall"


class StartupTest(unittest.TestCase):
    def test_missing_records_fail(self):
        with self.assertRaisesRegex(ValueError, "遗漏"):
            boot(DATA.parent / "preinstall-overflow/boot")

    def test_validation_evidence(self):
        report = verify(DATA)
        self.assertEqual(report, json.loads((DATA / "summary.json").read_bytes())["summary"])
        self.assertEqual(report["window_server_type5"], 0)
        self.assertEqual(report["dropped"], 0)
        self.assertGreater(report["plugin_failures"], 0)
        self.assertEqual(report["pages"]["pages"], 4)

    def test_last_page_edit_fails(self):
        report = json.loads((DATA / "pages.json").read_bytes())
        snap = report["access"]["before_close"]
        self.assertGreater(len(snap["rows"]), 384)
        snap["rows"][-1]["result"] += 1
        with self.assertRaises(ValueError):
            check_pages(report)


if __name__ == "__main__":
    unittest.main()
