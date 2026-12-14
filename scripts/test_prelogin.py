"""重放机型等待诊断，核对启动阶段的账号、窗口和 Metal 提交。"""

import json
import plistlib
import unittest
from pathlib import Path
from unittest.mock import patch

import tahoe_debug as dbg
import tahoe_prelogin as early
from prepare_tahoe import digest

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/prelogin"


def read(path):
    return json.loads(path.read_bytes())


class Board(unittest.TestCase):
    def test_boot_fields_are_independent(self):
        original = plistlib.dumps(
            {
                "Misc": {
                    "Serial": {"Init": True},
                    "Debug": {"Target": 0, "DisplayLevel": 0},
                },
                "NVRAM": {
                    "Add": {dbg.GUID: {"boot-args": "keepsyms=1"}},
                    "Delete": {dbg.GUID: ["boot-args"]},
                },
                "PlatformInfo": {
                    "UpdateDataHub": True,
                    "Automatic": False,
                    "SMBIOS": {"BoardProduct": ""},
                },
            }
        )
        new = dbg.board_config(original)
        profile = plistlib.loads(new)
        self.assertEqual(
            profile["PlatformInfo"].pop("DataHub"), {"BoardProduct": dbg.BOARD}
        )
        self.assertEqual(profile, plistlib.loads(original))
        with self.assertRaises(ValueError):
            dbg.board_config(new)
        logged = dbg.boot_target(original, original)
        both = dbg.boot_target(original, logged, board=True)
        self.assertEqual(dbg.boot_target(original, both, restore=True), new)
        self.assertEqual(dbg.boot_target(original, both, board=False), logged)
        with self.assertRaises(ValueError):
            dbg.boot_target(original, both + b" ", board=False)

    def test_correlated_samples(self):
        stage = BASE / "stall"
        meta = read(stage / "summary.json")
        halt = read(stage / "halt.json")
        self.assertEqual(len(halt["boots"]), 19)
        self.assertTrue(all(r["retries"] == 0 for r in halt["boots"][:-1]))
        self.assertEqual(meta["attempts_at_capture"], halt["boots"][-1]["retries"])
        self.assertGreater(meta["attempts_at_capture"], 100000)
        self.assertEqual(halt["marker"]["sata_ports"], 0)
        self.assertTrue(
            set(halt["marker"]["offsets"]).isdisjoint(
                {"bridge", "catalog", "root", "cpu"}
            )
        )
        report = (stage / "gdb-check.txt").read_text(encoding="utf8")
        self.assertIn("UUID " + meta["uuid"], report)
        self.assertEqual(
            meta["identifiers"], json.loads(report.split("present ")[1].splitlines()[0])
        )
        self.assertEqual(meta["identifiers"], {"board": False, "model": True})
        base = int(meta["base_unslid"], 16) + int(halt["marker"]["slide"], 16)
        self.assertEqual(base, int(meta["base_loaded"], 16))
        matching = []
        for row in meta["samples"]:
            path = stage / row["name"]
            snap = read(path)
            self.assertTrue(snap["detached"])
            self.assertEqual(snap["console"]["boot_time"], meta["epoch"])
            self.assertEqual(snap["raw_sha256"], digest(path.with_suffix(".txt")))
            frames = [
                int(a, 16) - 1 - base for a in snap["threads"][0].get("frames", [])
            ]
            offsets = [hex(a) for a in frames if 0 <= a < 0x31000]
            self.assertEqual(offsets, row["lilu_calls"])
            if offsets:
                self.assertEqual(offsets, ["0x14510", "0x9283"])
                matching.append(row["source"])
        self.assertEqual(matching, ["manual", "automatic"])

    def test_before_after(self):
        stage = BASE / "stall"
        previous = read(stage / "healthy-board.json")
        self.assertFalse(previous["efi_board"])
        for f in ("post-board.json", "upgrade-board.json", "final-board.json"):
            new = read(stage / f)
            self.assertTrue(new["efi_board"] and new["model_matches"])
            self.assertNotEqual(previous["boot"], new["boot"])
            for field in ("board", "efi_model_sha256", "root_board_sha256"):
                self.assertEqual(previous[field], new[field])

        series = read(stage / "series.json")
        self.assertEqual([r["index"] for r in series if r["lilu_model_retries"]], [19])
        self.assertEqual(series[18]["boot_time"], read(stage / "summary.json")["epoch"])
        self.assertFalse(series[18]["catalog"])
        self.assertGreaterEqual(len(series[21:]), 5)
        self.assertTrue(all(i["board_enabled"] and i["catalog"] for i in series[21:]))

    def test_retries_are_reported_once_without_postponing_capture(self):
        info = {"efi": "before"}
        with (
            patch.object(dbg, "VM") as vm,
            patch.object(dbg, "VMX"),
            patch.object(
                dbg,
                "settings",
                return_value={k.lower(): v for k, v in dbg.CHANGES.items()},
            ),
            patch.object(dbg, "current_console", return_value=info),
            patch.object(dbg, "describe"),
            patch.object(dbg, "sample") as sample,
            patch.object(dbg.time, "monotonic", return_value=0) as now,
            patch("builtins.print") as report,
        ):
            vm.__truediv__.return_value.is_file.return_value = True
            watch = dbg.BootWatch(Path("test"))
            info.update(read(BASE / "stall" / "halt.json")["marker"])
            for second in (46, 74, 90):
                now.return_value = second
                info["lilu_model_retries"] = 100 * second
                watch.poll()
            sample.assert_not_called()
            now.return_value = 91
            watch.poll()
            report.assert_called_once()
            self.assertIn("4600", report.call_args.args[0])
            sample.assert_called_once()


class Prelogin(unittest.TestCase):
    def test_identity(self):
        from unittest.mock import Mock

        g = Mock()
        g.boot.return_value = "current"
        state = {
            "primary": True,
            "defer": "control-metal",
            "boot": "current",
            "prelogin": {"owner": {"user": "dev", "uid": 501, "boot": "old"}},
        }
        with patch.object(early, "seat", return_value={"logged": 0, "uid": 0}):
            early.authorize(g, state, "dev", 501, 88)
            self.assertEqual(
                state["prelogin"]["activation_seat"], {"logged": 0, "uid": 0}
            )
            for name, uid in (("wrong", 501), ("dev", 502)):
                with self.assertRaises(ValueError):
                    early.authorize(g, state, name, uid, 88)
            with self.assertRaises(ValueError):
                early.authorize(g, dict(state, primary=False), "dev", 501, 88)
            g.boot.return_value = "old"
            with self.assertRaises(ValueError):
                early.authorize(g, dict(state, boot="old"), "dev", 501, 88)
        g.boot.return_value = "current"
        for uid, logged in ((502, 0), (88, 1), (0, 1)):
            with (
                patch.object(
                    early, "seat", return_value={"logged": logged, "uid": uid}
                ),
                self.assertRaises(ValueError),
            ):
                early.authorize(g, state, "dev", 501, 88)

    def test_online(self):
        from tahoe_device_queues import verify as queues
        from verify_metalcpp_triangle import verify as picture

        for version in ("160", "161"):
            folder = BASE / ("online-" + version)
            run = read(folder / "stopped.json")
            self.assertEqual(run["queue_execution"], queues(folder, run))
            self.assertEqual(
                read(folder / "verification.json"),
                json.loads(json.dumps(picture(folder))),
            )
            self.assertEqual(run["closed"]["released"], 1)
            self.assertEqual(run["closed"]["guards"], 1)

    def test_first_window_did_not_release(self):
        from tahoe_hotplug import receipt

        folder = BASE / "first-window"
        state = read(folder / "progress.json")
        self.assertEqual(state["waiting_execution"], receipt(folder, state))
        self.assertNotIn(b"MUX_CLOSED", (folder / "provider.txt").read_bytes())
        self.assertEqual(state["prelogin"]["after_copy"]["logged"], 0)
        self.assertEqual(state["prelogin"]["desktop"]["logged"], 1)
        self.assertEqual(len(read(folder / "app-reports.json")["cancelled"]), 17)
        self.assertTrue(state["removed"] and state["withdrawn"])
        self.assertNotEqual(read(folder / "after.json")["boot"], state["boot"])

    def test_guard_stops_without_transactions(self):
        from tahoe_boot_display import verify as complete
        from tahoe_catalog import validate_access
        from tahoe_hotplug import receipt
        from tahoe_metal import counters
        from tahoe_multiplex import fields

        folder = BASE / "guard"
        run = read(folder / "progress.json")
        partial = read(folder / "partial.json")
        self.assertNotEqual(partial["exit"], 0)
        self.assertFalse((folder / "stopped.json").exists())
        self.assertEqual(run["prelogin"], read(folder / "prelogin.json"))
        for filename in ("host", "provider"):
            self.assertEqual(
                partial[filename + "_sha256"], digest(folder / (filename + ".txt"))
            )
        self.assertEqual(partial["copy"], receipt(folder, run))
        device = run["main_device"]
        self.assertEqual(device, run["active"]["default"]["id"])
        self.assertEqual(device, run["active"]["displays"][0]["gpu"]["id"])
        trace = run["prelogin"]
        self.assertEqual(
            trace["copy"], counters(folder / "waiting.txt", "SYSTEM_BOOT_COPY")
        )
        self.assertEqual(trace["copy"]["console_uid"], 0)
        self.assertEqual(trace["copy"]["actor_uid"], trace["owner"]["uid"])
        self.assertEqual(trace["after_copy"]["logged"], 0)
        self.assertEqual(trace["desktop"]["uid"], trace["owner"]["uid"])
        self.assertLess(trace["copy"]["time_us"], trace["desktop"]["second"] * 1000000)
        boot = folder / "boot"
        with self.assertRaisesRegex(ValueError, "显示事务未在 Metal 激活后单独启用"):
            complete(boot)
        self.assertEqual(
            digest(boot / "boot.ndjson"), read(boot / "removed.json")["sha256"]
        )
        events = [
            json.loads(t) for t in (boot / "boot.ndjson").read_bytes().splitlines()
        ]
        self.assertTrue(
            all("transactions" not in e and "server_exit" not in e for e in events)
        )
        q = [e for e in events if "version" in e][-1]
        validate_access(q, device, run["node"]["JKPublicationMode"])
        self.assertEqual(q["pending"] + q["dropped"], 0)
        (win,) = [e for e in q["rows"] if e["kind"] == 26]
        self.assertEqual(win["pid"], run["ready"]["pid"])
        self.assertEqual((win["key"], win["count"]), (0, 2))
        ws = int(run["window_server"])

        def first(pid, t):
            return min(
                e["first"]
                for e in q["rows"]
                if e["pid"] == pid
                and e["kind"] == 1
                and e["key"] == t
                and not e["result"]
            )

        self.assertLess(first(trace["copy"]["pid"], 5), first(ws, 4))
        self.assertFalse(
            any(e["kind"] == 1 and e["key"] == 5 and e["pid"] == ws for e in q["rows"])
        )
        path = folder / "provider.txt"
        cancelled = [
            fields(row, b"MUX_DISCONNECT")
            for row in path.read_bytes().splitlines()
            if row.startswith(b"MUX_DISCONNECT ")
        ]
        self.assertEqual(len(cancelled), 2)
        self.assertEqual(cancelled[0], run["startup_disconnect"])
        self.assertEqual(
            sorted(r["client"] for r in cancelled),
            read(folder / "app-reports.json")["cancelled"],
        )
        closed = counters(path, "MUX_CLOSED")
        self.assertEqual(closed, partial["closed"])
        self.assertEqual((closed["released"], closed["guards"]), (1, 1))
        self.assertEqual(
            partial["display_sha256"], digest(folder / "display-service.txt")
        )
        self.assertIn(
            "library_validation_failure",
            (folder / "display-service.txt").read_text("utf8"),
        )
        self.assertTrue(
            any(
                "Software compositor activated" in t
                for t in read(folder / "composition.json")["logs"]
            )
        )
        release = read(boot / "control-release.json")
        self.assertEqual(release["before"], run["boot"])
        self.assertEqual(release["after"], read(folder / "after.json")["boot"])
        self.assertFalse(release["controls"] or release["clients"] or release["nodes"])

    def test_isolation_and_drawing(self):
        from tahoe_device_queues import verify as queues
        from tahoe_isolation import verify as isolation
        from verify_metalcpp_triangle import verify as picture

        folder = BASE / "isolation"
        run = read(folder / "stopped.json")
        self.assertEqual(run["queue_execution"], queues(folder, run))
        self.assertEqual(run["isolation_results"], isolation(folder, run))
        self.assertEqual(run["isolation_results"]["local"]["host"]["cancelled"], 1)
        self.assertEqual(run["isolation_results"]["reuse"]["host"]["readback"], 135168)
        self.assertEqual(run["isolation_results"]["hold"]["host"]["readback"], 135168)
        self.assertEqual(
            read(folder / "verification.json"), json.loads(json.dumps(picture(folder)))
        )
        self.assertEqual(run["closed"]["released"], 1)
        self.assertEqual(run["closed"]["guards"], 1)
        self.assertEqual(
            run["driver"]["loaded"],
            read(BASE / "guard" / "boot" / "armed.json")["driver"]["loaded"],
        )

    def test_controlled_clients(self):
        from tahoe_metal import counters

        folder = BASE / "swift"
        state = read(folder / "stopped.json")
        self.assertEqual(state["stop"]["sessions"], 3)
        for k in ("host", "provider"):
            self.assertEqual(digest(folder / (k + ".txt")), state[k + "_sha256"])
        for k, size in (("before", 1032), ("effects", 1032), ("managed", 852978)):
            path = folder / (k + ".txt")
            self.assertEqual(path.read_bytes().splitlines()[0], b"0")
            service = counters(path, "METAL_SERVICE")
            self.assertEqual(service["created"], service["released"])
            self.assertEqual(service["upload"], size)
            self.assertEqual(service["gpu_ns"], 0)

    def test_first_rejected_object(self):
        from tahoe_hotplug import receipt

        folder = BASE / "control-decline"
        run = read(folder / "progress.json")
        partial = read(folder / "partial.json")
        self.assertEqual(receipt(folder, run), partial["copy"])
        self.assertEqual(partial["closed"]["released"], 1)
        self.assertEqual(partial["closed"]["guards"], 1)
        messages = read(folder / "client-events.json")
        self.assertEqual(messages["status"], 0)
        self.assertEqual(messages["boot"], run["boot"])
        peers = read(folder / "app-reports.json")["cancelled"]
        self.assertEqual(len(peers), 2)
        for pid in peers:
            events = [e for e in messages["events"] if f"[{pid}:" in e]
            self.assertIn("JKGPU_CONTROL_DECLINED", events[0])
            self.assertIn("type=520 bytes=104", events[0])
            self.assertIn("JKGPU_BUFFER_DECLINED", events[1])
        self.assertFalse((folder / "stopped.json").exists())

    def test_view_transfers(self):
        import tahoe_depth
        from verify_metalcpp_triangle import verify as pixels
        from tahoe_device_queues import verify as queues

        folder = BASE / "view"
        run = read(folder / "stopped.json")
        proof = tahoe_depth.verify_view(folder, run)
        self.assertEqual(proof, run["view_execution"])
        self.assertEqual(proof["host"]["gpu_ns"], proof["service"]["gpu_ns"])
        self.assertEqual(proof["host"]["readback"], 41 * 256 * 2)
        self.assertEqual(run["queue_execution"], queues(folder, run))
        self.assertEqual(
            read(folder / "verification.json"), json.loads(json.dumps(pixels(folder)))
        )
        self.assertTrue(run["clean_checkout"] and run["removed"] and run["withdrawn"])
        self.assertEqual(run["closed"]["released"], 1)
        self.assertEqual(run["closed"]["guards"], 1)

    def test_held_views(self):
        from tahoe_hotplug import receipt
        from tahoe_multiplex import fields

        folder = BASE / "held"
        run = read(folder / "progress.json")
        partial = read(folder / "partial.json")
        self.assertEqual(receipt(folder, run), partial["copy"])
        self.assertEqual(partial["reason"], "drain")
        self.assertEqual(partial["exit"], 1)
        self.assertTrue(run["removed"] and run["withdrawn"])
        self.assertNotEqual(run["boot"], read(folder / "after.json")["boot"])
        log = (folder / "provider.txt").read_bytes()
        self.assertIn(b"LIVE_DRAIN active=2", log)
        self.assertNotIn(b"MUX_CLOSED", log)
        self.assertNotIn(b"MUX_DISCONNECT", log)
        self.assertEqual(read(folder / "client-events.json")["events"], [])
        host = (folder / "host.txt").read_bytes().splitlines()
        held = read(folder / "drain.json")["held"]
        clients = [
            fields(t, b"SYSTEM_QUEUE")
            for t in log.splitlines()
            if t.startswith(b"SYSTEM_QUEUE ")
        ]
        for pid in held:
            (token,) = [r["slot"] for r in clients if r["client"] == pid]
            prefix = f"MUX_TRACE slot={token} ".encode()
            views = [
                fields(line[len(prefix) :], b"METAL_VIEW_REQUEST")
                for line in host
                if line.startswith(prefix + b"METAL_VIEW_REQUEST ")
            ]
            self.assertGreaterEqual(len(views), 1)
            self.assertTrue(
                all(
                    (v["format"], v["width"], v["height"], v["pitch"])
                    == (80, 128, 128, 512)
                    for v in views
                )
            )

    def test_updated_service(self):
        import tahoe_depth
        from tahoe_isolation import verify as isolation
        from verify_metalcpp_triangle import verify as pixels
        from tahoe_device_queues import verify as queues

        folder = BASE / "recheck"
        run = read(folder / "stopped.json")
        self.assertEqual(run["view_execution"], tahoe_depth.verify_view(folder, run))
        self.assertEqual(run["queue_execution"], queues(folder, run))
        self.assertEqual(run["isolation_results"], isolation(folder, run))
        self.assertEqual(
            read(folder / "verification.json"), json.loads(json.dumps(pixels(folder)))
        )

    def test_prelogin_full(self):
        from tahoe_depth import verify_view
        from tahoe_device_queues import verify as queues
        from verify_metalcpp_triangle import verify as picture
        from tahoe_graphics_control import verify as control

        folder = BASE / "primary"
        run = read(folder / "stopped.json")
        result = early.verify(folder)
        self.assertTrue(result["before_login"] and result["before_pipe_open"])
        self.assertEqual(result, read(folder / "replay.json"))
        self.assertEqual(verify_view(folder, run), run["view_execution"])
        self.assertEqual(queues(folder, run), run["queue_execution"])
        self.assertEqual(
            run["binaries"], read(BASE / "recheck" / "stopped.json")["binaries"]
        )
        self.assertEqual(
            read(folder / "verification.json"), json.loads(json.dumps(picture(folder)))
        )
        self.assertEqual(result["memory"][1]["key"], 1)
        self.assertEqual(result["ws_device_opens"], 0)
        self.assertGreater(result["plugin_refusals"], 0)
        self.assertTrue(control(folder)["paired"])
        self.assertEqual(read(folder / "controls-after.json")["controls"], [])
        self.assertNotEqual(run["boot"], read(folder / "after.json")["boot"])
        self.assertTrue(run["retired_clients"])
        self.assertTrue(all(r["start"]["pending"] == 0 for r in run["retired_clients"]))

    def test_retire_requires_host_ack(self):
        from tempfile import TemporaryDirectory
        import shutil

        folder = BASE / "primary"
        run = read(folder / "stopped.json")
        with TemporaryDirectory() as work:
            d = Path(work)
            shutil.copyfile(folder / "provider.txt", d / "provider.txt")
            original = (folder / "host.txt").read_bytes()
            token = run["retired_clients"][0]["host"]["token"]
            rows = original.splitlines(keepends=True)
            changed = b"".join(
                t.replace(b"cancelled=1", b"cancelled=0")
                if t.startswith(f"LIVE_RELEASE token={token} ".encode())
                else t
                for t in rows
            )
            self.assertNotEqual(original, changed)
            (d / "host.txt").write_bytes(changed)
            with self.assertRaises(ValueError):
                early.retired_clients(d, run | {"host_sha256": digest(d / "host.txt")})

    def test_late_requests_occurred_after_release(self):
        from datetime import datetime, timezone, timedelta

        folder = BASE / "primary"
        close = json.loads((folder / "boot/boot.ndjson").read_bytes().splitlines()[-1])
        log = read(folder / "client-events.json")
        state = read(folder / "stopped.json")
        self.assertEqual((log["boot"], log["status"]), (state["boot"], 0))
        self.assertEqual(close["closed"], 0)
        self.assertEqual(len(log["events"]), 14)
        retired = {r["start"]["client"] for r in state["retired_clients"]}
        self.assertIn(888, retired)
        tz = timezone(timedelta(hours=-8))
        for line in log["events"]:
            self.assertIn("Spotlight[888:", line)
            self.assertIn("JKGPU_BUFFER_DECLINED bytes=65536 options=16", line)
            stamp = datetime.strptime(line[:23], "%Y-%m-%d %H:%M:%S.%f").replace(
                tzinfo=tz
            )
            self.assertGreater(stamp.timestamp(), close["time_us"] / 1e6)
