"""对照普通进程和 WindowServer 的真实显示管线访问。"""

import json
import unittest
from pathlib import Path
from unittest.mock import Mock

from tahoe_boot_display import verify
from tahoe_catalog import SYSTEM_MODES, validate_access
from tahoe_driver import Guest
from verify_display_transactions import verify as transactions

ROOT = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/display-association"


def read(name):
    return json.loads((ROOT / name).read_bytes())


class PipeAccess(unittest.TestCase):
    def test_rejected_gamma_requests(self):
        for name in ["display-gamma", "display-passthrough", "color-error"]:
            with self.subTest(name=name):
                path = ROOT.parent / name
                actual = transactions(path)
                self.assertEqual(
                    actual, json.loads((path / "results.json").read_bytes())["transactions"]
                )
                self.assertEqual(actual["submitted"], actual["rejected"])
                self.assertEqual(actual["gamma"]["completed"], 0)
                self.assertEqual(
                    actual["gamma"]["framebuffer"],
                    [{"curve": "identity", "status": "0xe00002c7", "count": actual["submitted"]}],
                )
                self.assertFalse(actual["render_queues"])
                self.assertEqual(actual["metal_opens"], 0)

    def test_linear_passthrough(self):
        path = ROOT.parent / "color-linear"
        result = transactions(path)
        self.assertEqual(result, json.loads((path / "results.json").read_bytes())["transactions"])
        gamma = result["gamma"]
        n = result["submitted"]
        self.assertGreater(n, 0)
        self.assertEqual(result["payloads"], [{"size": 280, "count": n, "fields": ["gamma"]}])
        self.assertEqual(gamma["source"], [{"different": 6, "max_error_16bit": 1, "count": n}])
        self.assertEqual(gamma["linear"], [{"source": True, "output": True, "count": n}])
        self.assertEqual(gamma["unchanged"], n)
        self.assertEqual(gamma["passthrough"], [{"curve": "identity", "status": "0x0", "count": n}])
        self.assertFalse(gamma["framebuffer"])
        self.assertEqual(gamma["completed"], 0)
        self.assertEqual(result["empty_completed"], 0)
        self.assertEqual(result["rejected"], 0)
        self.assertFalse(result["render_queues"])
        self.assertEqual(result["metal_opens"], 0)

    def test_window_server_transaction_payloads(self):
        path = ROOT.parent / "display-transactions"
        report = transactions(path)
        self.assertEqual(report, json.loads((path / "analysis.json").read_bytes()))
        self.assertEqual(report["submitted"], report["rejected"])
        self.assertEqual(report["payloads"], [{"count": 5, "fields": ["gamma"], "size": 280}])
        self.assertEqual(report["dirty"], [{"count": 5, "mask": "0x0"}])
        self.assertEqual(report["metal_opens"], 0)
        self.assertFalse(report["render_queues"])

    def test_ssh_exit_status(self):
        ssh = Mock()
        stream, out, err = Mock(), Mock(), Mock()
        out.read.return_value = err.read.return_value = b""
        ssh.exec_command.return_value = stream, out, err
        client = Guest(ssh, None)
        out.channel.recv_exit_status.return_value = -1
        with self.assertRaises(ConnectionError):
            client.read("/usr/bin/shasum")
        self.assertEqual(client.execute(["/usr/bin/shasum"], allow_failure=True)[0], -1)
        out.channel.recv_exit_status.return_value = 1
        with self.assertRaises(RuntimeError):
            client.read("/usr/bin/shasum")

    def test_desktop_process_denied(self):
        data = read("unprivileged.json")
        self.assertTrue(data["withdrawn"])
        call = data["explicit"]
        self.assertEqual(call["entry"], data["node"]["IORegistryEntryID"])
        self.assertNotEqual(call["pid"], int(data["ws"]))
        first, second = call["opens"]
        self.assertEqual(
            first,
            {
                "type": 4,
                "handle": 1,
                "result": 0,
                "associate": 0xE00002C1,
                "capabilities": 0,
                "disabled": 1,
                "begin": 0xE00002C7,
            },
        )
        self.assertEqual(second, {"type": 5, "handle": 1, "result": 0})
        sample = data["access"]["before_close"]
        validate_access(sample, call["entry"], SYSTEM_MODES["serve-pipe"])
        rows = [
            (r["kind"], r["key"], r["result"])
            for r in sample["rows"]
            if r["pid"] == call["pid"] and r["kind"] >= 3
        ]
        self.assertEqual(rows, [(3, 0, first["associate"]), (3, 2, 0), (3, 4, first["begin"])])
        self.assertEqual(sample["dropped"] + sample["pending"], 0)

    def test_window_server_binds_but_cannot_present(self):
        study = verify(ROOT / "boot")
        stopped = read("stopped.json")
        self.assertEqual(study, stopped["boot_study"])
        self.assertEqual(study["entry"], stopped["main_device"])
        rows = study["window_server"]
        self.assertEqual(study["pipe_attempts"], 2)
        visits = {(r["kind"], r["key"]): (r["result"], r["count"]) for r in rows}
        self.assertEqual(visits[(1, 4)], (0, 2))
        self.assertEqual(visits[(4, 0)], (0, 2))
        self.assertNotIn((1, 5), visits)
        for k in (4, 7, 8):
            self.assertEqual(visits[(4, k)], (0xE00002C7, 5))
        self.assertTrue(stopped["withdrawn"] and stopped["removed"])
        self.assertFalse(stopped["nodes"] or stopped["clients"])


if __name__ == "__main__":
    unittest.main()
