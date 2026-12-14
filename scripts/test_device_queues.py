"""校验普通应用的并发命令、跨队列缓冲区及四条绘图队列。"""

import json
import unittest
from pathlib import Path

from prepare_tahoe import digest
from tahoe_boot_display import verify as verify_boot
from tahoe_device_queues import measure, verify
from tahoe_metal import counters
from tahoe_surface_mix import verify as verify_mix
from verify_deferred_metal import same_device
from verify_deferred_metal import verify as verify_hotplug
from verify_present_samples import verify as presented

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14"
DEVICE = BASE / "device-queues"
MIX = BASE / "primary-queues"


def read(path):
    return json.loads(path.read_bytes())


def trace(folder, slot):
    prefix = f"MUX_TRACE slot={slot} ".encode()
    return [
        line[len(prefix) :]
        for line in (folder / "host.txt").read_bytes().splitlines()
        if line.startswith(prefix)
    ]


class DeviceQueues(unittest.TestCase):
    def test_dynamic_window_and_timing(self):
        path = DEVICE / "present"
        baseline = read(DEVICE / "delayed/stopped.json")
        for name, mismatches in (("near", 14 * 456), ("clear", 0)):
            folder = path / name
            session = read(folder / "stopped.json")
            self.assertEqual(session["binaries"], baseline["binaries"])
            self.assertEqual(session["host_binary_sha256"], baseline["host_binary_sha256"])
            result = presented(folder)
            self.assertEqual(result, read(folder / "verified.json"))
            self.assertEqual(result["callbacks"], {"presented": 0, "dropped": 145, "unanswered": 0})
            self.assertEqual([r["outer_mismatch"] for r in result["samples"]], [mismatches] * 6)
        first = read(path / "near/present.json")
        last = read(path / "clear/present.json")
        self.assertEqual(first["exe"], last["exe"])
        self.assertEqual(first["window"]["bounds"], last["window"]["bounds"])
        self.assertEqual(first["other_windows"], [read(path / "clear/settings.json")["area"]])
        self.assertEqual(last["boot"], read(path / "clear/after.json")["boot"])

    def test_drawing_after_id_fix(self):
        path = DEVICE / "recheck"
        baseline = read(DEVICE / "delayed/stopped.json")
        result = verify_mix(path)
        self.assertEqual(result, read(path / "verified.json"))
        self.assertEqual(read(path / "observed.json")["binaries"], baseline["binaries"])
        self.assertEqual(result["total_pixels"], 809935)

    def test_held_across_96_submissions(self):
        path = DEVICE / "delayed"
        state = read(path / "stopped.json")
        old = DEVICE / "delayed-failure"
        self.assertEqual(read(old / "delay.json")["rc"], 6)
        self.assertIn("Metal 对象编号无效或重复", (old / "host.txt").read_text(encoding="utf8"))
        self.assertEqual(digest(old / "Delayed.m"), state["queue_client"]["source"])
        self.assertEqual(state["queue_client"]["delayed"], 96)
        accepted = verify(path, state)
        self.assertEqual(state["queue_execution"], accepted)
        self.assertEqual(accepted["queues"]["first_count"], 258)
        self.assertEqual(accepted["queues"]["second_count"], 354)
        online = verify_hotplug(path)
        self.assertEqual(online["entry"], accepted["client"]["entry"])
        self.assertEqual(
            len({online["client"]["pid"], online["window_server"], accepted["client"]["pid"]}), 3
        )
        self.assertEqual(state["boot"], read(path / "after.json")["boot"])

    def test_parallel(self):
        state = read(DEVICE / "stopped.json")
        self.assertEqual(verify(DEVICE, state), state["queue_execution"])
        self.assertEqual(state["queue_execution"]["service"]["commands"], 516)
        self.assertTrue(state["clean_checkout"] and state["withdrawn"] and state["removed"])
        self.assertEqual(state["window_server"], state["ws_after"])
        self.assertFalse(state["nodes"] or state["clients"])

    def test_interleaved_fills(self):
        result = read(DEVICE / "comparison.json")
        state = read(DEVICE / "stopped.json")
        for key, n, mode in (("guest", 1024, "two"), ("one", 128, "one")):
            record = read(DEVICE / (key + ".json"))
            client = DEVICE / (key + ".txt")
            self.assertEqual(record["rc"], 0)
            self.assertEqual(record["source"], result["adapted"])
            self.assertEqual(record["log"], digest(client))
            self.assertEqual(record["entry"], state["node"]["IORegistryEntryID"])
            self.assertEqual(record["boot"], state["boot"])
            self.assertTrue(
                client.read_bytes().startswith(
                    f"RESULT PASS {mode}: {n} command buffers completed".encode()
                )
            )
            svc = counters(client, "METAL_SERVICE")
            stats = result[key]["host"]
            self.assertEqual(svc["created"], svc["released"])
            self.assertEqual(svc["commands"], n)
            self.assertEqual(svc["readback"], n * 256)
            self.assertEqual(stats["submits"], n)
            self.assertEqual(stats["gpu_ns"], svc["gpu_ns"])
            self.assertEqual(stats["fences"], 16 if mode == "two" else 8)
            if mode == "two":
                rows = trace(DEVICE, result[key]["slot"])
                self.assertEqual(measure(rows, 512, 512, client)["queues"], result[key]["queues"])

    def test_mismatched_rings_and_counts(self):
        rows = trace(DEVICE, 1)
        self.assertEqual(measure(rows, 258, 258)["queues"]["first_count"], 258)
        with self.assertRaises(ValueError):
            measure(rows, 257, 259)
        for old, new in [
            (b"sq=138936320", b"sq=138412032"),
            (b"fences=16", b"fences=8"),
            (b"second_gpu_ns=", b"second_gpu_ns=1"),
        ]:
            with self.assertRaises(ValueError):
                measure([r.replace(old, new) for r in rows], 258, 258)

    def test_primary_composition(self):
        service = read(DEVICE / "stopped.json")
        run = read(MIX / "observed.json")
        self.assertEqual(run["binaries"], service["binaries"])
        self.assertEqual(run["host_binary_sha256"], service["host_binary_sha256"])
        self.assertEqual(run["boot_study"], verify_boot(MIX / "boot"))
        entry = same_device(run["display_node"], run["node"])
        result = verify_mix(MIX)
        self.assertEqual(result, read(MIX / "verified.json"))
        self.assertEqual(result["primary"]["entry"], entry)
        self.assertEqual(result["total_pixels"], 809935)
        self.assertEqual(result["app_queues"]["queues"]["second_count"], 2)
        self.assertEqual(result["producer_queues"]["queues"]["second_count"], 3)
        self.assertNotIn(int(run["ws"]), [result["app"]["pid"], result["producer"]])
        self.assertEqual(run["boot"], read(MIX / "after.json")["boot"])
        self.assertEqual(read(MIX / "diagnostics.json")["reports"], {"system": [], "user": []})
