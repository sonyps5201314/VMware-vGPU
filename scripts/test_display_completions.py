"""从 WindowServer 的驱动请求、系统日志及投影画面复核显示事务。"""

import json
import unittest
from pathlib import Path

from prepare_tahoe import digest
from tahoe_boot_display import verify as verify_boot
from tahoe_catalog import DEFERRED, validate_access
from tahoe_graphics_control import verify as control
from verify_display_transactions import verify as transactions

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/display-completions"


def read(path):
    return json.loads(path.read_bytes())


class DisplayCompletions(unittest.TestCase):
    def test_old_mode_and_conditional_activation(self):
        previous = BASE.parent / "boot-trace/primary"
        proof = control(previous)
        self.assertTrue(proof["paired"])
        self.assertGreater(proof["pipe_lookup_errors"], 0)
        self.assertNotIn("transactions", proof)
        report = read(BASE / "driver/passed.json")
        self.assertEqual(report["target"], report["build"])
        self.assertEqual(report["target"]["uuid"], report["observations"][-1]["loaded"])
        self.assertEqual(report["target"]["version"], "1.15.0")

    def test_unsupported_stream(self):
        p = BASE / "no-stream"
        log = p / "boot/boot.ndjson"
        removal = read(p / "boot/removed.json")
        self.assertTrue(removal["removed"] and not removal["nodes"] and not removal["job"])
        self.assertEqual(removal["sha256"], digest(log))
        snaps = [
            json.loads(t) for t in log.read_bytes().splitlines() if t.startswith(b'{"version":')
        ]
        report = read(p / "crashes.json")
        self.assertEqual(len(report["reports"]), 8)
        self.assertEqual(report["boot"], removal["boot"])
        self.assertNotIn(b'"activate":', log.read_bytes())
        entry = read(p / "withdraw.json")["node"]["IORegistryEntryID"]
        validate_access(snaps[-1], entry, DEFERRED["control-metal"])
        self.assertEqual(snaps[-1]["dropped"], 0)
        for incident in report["reports"]:
            self.assertEqual(incident["exception"]["signal"], "SIGABRT")
            self.assertEqual(
                incident["frames"][4],
                {
                    "image": "CoreDisplay",
                    "symbol": "CoreDisplay_CreateDisplayForCGXDisplayDevice",
                    "offset": 289801,
                },
            )
            matches = [
                r
                for r in snaps[-1]["rows"]
                if r["pid"] == incident["pid"] and r["kind"] == 17 and r["key"] == 0x921
            ]
            self.assertEqual([(r["count"], r["result"]) for r in matches], [(2, 0xE00002C7)])
        self.assertFalse(read(p / "control.json")["activated"])
        self.assertIn("0x80e", str(read(p / "capabilities.json")["events"]))
        self.assertIn("capabilities with no devices", str(read(p / "capabilities.json")["events"]))

    def test_upgrade(self):
        first = read(BASE / "driver/retained.json")
        second = read(BASE / "upgrade/passed.json")
        self.assertEqual(first["unload"]["code"], 71)
        self.assertEqual(
            first["observations"][-1]["package"], second["retained"]["observation"]["package"]
        )
        self.assertEqual(
            second["retained"]["control"]["JKAcceleratorID"],
            read(BASE / "no-stream/withdraw.json")["node"]["IORegistryEntryID"],
        )
        self.assertTrue(second["restart_requested"] and second["startup_marker"])
        self.assertEqual(second["target"]["version"], "1.15.1")
        self.assertEqual(second["target"]["uuid"], second["observations"][-1]["loaded"])

    def test_capable_but_no_metal(self):
        p = BASE / "device-failed"
        removed = read(p / "boot/removed.json")
        report = read(p / "assert.json")
        self.assertEqual(report["frames"][4]["offset"], 289801)
        self.assertEqual(
            report["frames"][4]["symbol"], "CoreDisplay_CreateDisplayForCGXDisplayDevice"
        )
        self.assertEqual(
            report["display_uuid"].upper(), read(p / "core-display.json")["uuid"].upper()
        )
        self.assertEqual(report["signal"], "SIGABRT")
        self.assertEqual(len(read(p / "diagnostics.json")["reports"]["system"]), 1)
        self.assertTrue(removed["removed"] and not removed["nodes"] and not removed["clients"])
        with self.assertRaisesRegex(ValueError, "WindowServer"):
            verify_boot(p / "boot")
        records = [json.loads(line) for line in (p / "boot/boot.ndjson").read_bytes().splitlines()]
        self.assertEqual([r["server_exit"] for r in records if "server_exit" in r], [report["pid"]])
        snap = [r for r in records if "version" in r][-1]
        validate_access(snap, snap["entry"], DEFERRED["control-metal"])
        self.assertEqual(snap["dropped"], 0)
        rows = [row for row in snap["rows"] if row["pid"] == report["pid"]]

        def count(kind, key):
            return sum(
                row["count"]
                for row in rows
                if row["kind"] == kind and row["key"] == key and not row["result"]
            )

        self.assertEqual(count(17, 0x921), 2)
        self.assertEqual(count(17, 0x711), 30)
        self.assertEqual(count(20, 1), 1)
        self.assertFalse(count(1, 5))
        self.assertFalse(any("activate" in r for r in records))
        self.assertFalse(read(p / "boot/control-release.json")["controls"])

    def test_stopped_experiment_does_not_verify(self):
        with self.assertRaises(ValueError):
            verify_boot(BASE / "no-stream/boot")

    def test_control_counts(self):
        from tahoe_depth import verify as depth
        from tahoe_device_queues import verify as dual
        from tahoe_isolation import verify as isolation
        from verify_deferred_metal import verify as notification

        p = BASE / "primary"
        r = read(p / "stopped.json")
        v = control(p)
        self.assertEqual(v, read(p / "control.json"))
        self.assertEqual(
            read(p / "summary.json"), {"notification": notification(p), "display": transactions(p)}
        )
        self.assertEqual(depth(p, r), r["depth_execution"])
        self.assertEqual(dual(p, r), r["queue_execution"])
        self.assertEqual(isolation(p, r), r["isolation_results"])
        self.assertEqual(r["boot"], read(p / "diagnostics.json")["boot"])
        self.assertEqual(read(p / "diagnostics.json")["reports"], {"system": [], "user": []})
        self.assertEqual(r["driver"]["loaded"], read(BASE / "late/passed.json")["target"]["uuid"])
        old = read(BASE.parent / "boot-trace/primary/stopped.json")
        self.assertEqual(r["host_binary_sha256"], old["host_binary_sha256"])
        self.assertEqual(r["binaries"], old["binaries"])
        self.assertEqual(r["primitive"]["binary"], old["primitive"]["binary"])
        for name, app in old["argument_samples"].items():
            self.assertEqual(r["argument_samples"][name]["binary"], app["binary"])
        self.assertTrue(v["paired"])

        self.assertEqual(v["transactions"]["order"], sorted(set(v["transactions"]["order"])))
        self.assertEqual(len(v["transactions"]["order"]), 4)
        self.assertGreater(v["transactions"]["ws_before"], 0)
        self.assertEqual(v["ws_device_opens"], 0)
        self.assertEqual(v["transactions"]["ws_after"], 0)
        self.assertEqual(v["transactions"]["callbacks"], 0)
        self.assertTrue(v["software_events"])
        for name, enabled in (("early", False), ("ready", True)):
            row = r["pipe_query"][name]
            self.assertEqual(row["entry"], r["main_device"])
            (data,) = row["opens"]
            self.assertEqual(
                (data["enabled"], data["disabled"], data["capabilities"]),
                (int(enabled), int(not enabled), 0),
            )
        self.assertEqual(r["boot"], read(p / "boot/control-release.json")["before"])
        self.assertEqual(
            read(p / "boot/control-release.json")["after"], read(p / "after.json")["boot"]
        )
        self.assertFalse(read(p / "controls-after.json")["controls"])

    def test_regressions(self):
        from verify_metalcpp_triangle import verify

        p = BASE / "primary"
        r = read(p / "stopped.json")
        for name in ("01-primitive", *r["argument_samples"]):
            app = p if name == "01-primitive" else p / name
            result = verify(p, name)
            self.assertEqual(json.loads(json.dumps(result)), read(app / "verification.json"))

    def test_vix_partial_frame(self):
        from PIL import Image
        from verify_metalcpp_triangle import (
            edges_covered,
            f32,
            instance_sample,
            instances,
        )

        app = BASE / "split-frame/04-instancing"

        def projection(n):
            angle = 0
            for _ in range(n):
                angle = f32(angle + f32(0.01))
            data = {}
            for _, color, verts in instances(angle):
                hit = edges_covered(verts)
                xx, yy = zip(*verts, strict=True)
                for y in range(max(20, min(yy) // 256), min(492, max(yy) // 256 + 1)):
                    for x in range(max(20, min(xx) // 256), min(492, max(xx) // 256 + 1)):
                        if hit(x, y):
                            data[x, y] = color
            return data

        with Image.open(app / "frame-1.png") as frame:
            with self.assertRaisesRegex(ValueError, "未唯一匹配"):
                instance_sample(frame, 137)
            px = frame.load()
            counts = [0] * 4
            older, newer = projection(71), projection(72)

            def misses(data, pos):
                c = data.get(pos)
                return int(
                    max(abs(a - b) for a, b in zip(px[pos], c or (255, 0, 0), strict=True))
                    > (1 if c else 0)
                )

            for y in range(20, 492):
                for x in range(20, 492):
                    counts[misses(older, (x, y)) * 2 + misses(newer, (x, y))] += 1
            self.assertEqual(counts, [205656, 6019, 11109, 0])

    def test_displaced_surface(self):
        from tahoe_metal import counters
        from verify_metalcpp_triangle import layer_lifetime

        p = BASE / "primary/06-lighting"
        proof = read(p / "verification.json")
        text = (p / "client.txt").read_bytes()
        host = proof["host"]
        report = counters(p / "client.txt", "METAL_SERVICE")
        self.assertEqual(layer_lifetime(text, report, host), proof["layer_lifetime"])
        self.assertEqual(proof["layer_lifetime"]["closed"], [{"id": 234, "copies": 10}])
        for change in (
            text.replace(b"LAYER_RELEASE surface=234", b"LAYER_RELEASE surface=888"),
            text.replace(b"LAYER_RELEASE surface=234", b""),
            text.replace(
                b"LAYER_RELEASE surface=234", b"LAYER_RELEASE surface=234\nLAYER_COPY surface=234"
            ),
            text.replace(
                b"METAL_EXIT_RETAINED queue=1 objects=26", b"METAL_EXIT_RETAINED queue=1 objects=28"
            ),
        ):
            with self.assertRaises(ValueError):
                layer_lifetime(change, report, host)

    def test_mode_roundtrip_and_device_identity(self):
        from tahoe_graphics_control import verify_modes

        r = read(BASE / "primary/stopped.json")
        self.assertEqual(verify_modes(r), [[2059, 1372], [2048, 1280], [2059, 1372]])
        r["modes"]["steps"][1]["route"]["current"] = 0
        with self.assertRaises(ValueError):
            verify_modes(r)


if __name__ == "__main__":
    unittest.main()
