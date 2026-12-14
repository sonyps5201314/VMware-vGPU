"""重放 Tahoe 的系统 Core Animation 绘制、原版应用与窗口服务归属。"""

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
from tahoe_graphics_control import verify as graphics
from tahoe_isolation import verify as isolated
from tahoe_prelogin import verify as prelogin
from verify_metalcpp_triangle import verify as original

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/ca-renderer"


def read(p):
    return json.loads(p.read_bytes())


class QuartzCore(unittest.TestCase):
    def test_actual_frames(self):
        for key in ("online", "primary"):
            with self.subTest(key=key):
                folder = BASE / key
                run = read(folder / "stopped.json")
                self.assertTrue(run["clean_checkout"])
                proof = ca.verify(folder, run)
                self.assertEqual(proof, read(folder / "animation/verified.json"))
                self.assertEqual(proof["pixels"], 10368000)
                self.assertEqual(proof["host"]["readback"], 41472000)
                self.assertEqual(proof["library"]["parts"], 25)
                self.assertEqual(proof["primary"], key == "primary")
                self.assertNotEqual(proof["pid"], proof["window_server"])
                self.assertEqual(queues(folder, run), run["queue_execution"])
                self.assertEqual(verify_view(folder, run), run["view_execution"])
                self.assertEqual(
                    json.loads(json.dumps(original(folder))), read(folder / "verification.json")
                )
                if key == "online":
                    self.assertEqual(isolated(folder, run), run["isolation_results"])
                else:
                    self.assertEqual(
                        read(BASE / "online" / "stopped.json")["binaries"], run["binaries"]
                    )

    def test_window_server_attribution(self):
        folder = BASE / "primary"
        entry = prelogin(folder)
        gfx = graphics(folder)
        self.assertTrue(entry["before_login"] and gfx["paired"])
        self.assertEqual(gfx["ws_device_opens"], 0)
        self.assertGreater(gfx["plugin_refusals"], 0)
        self.assertEqual(entry["entry"], read(folder / "animation/verified.json")["entry"])
        self.assertTrue(
            any(
                "Software compositor activated" in t
                for t in read(folder / "boot/composition.json")["logs"]
            )
        )

    def test_background_clients(self):
        folder = BASE / "primary"
        run = read(folder / "stopped.json")
        snapshot = read(folder / "clients.json")
        self.assertEqual(snapshot["boot"], run["boot"])
        self.assertEqual(snapshot["ws"], run["window_server"])
        self.assertEqual([n["IORegistryEntryID"] for n in snapshot["nodes"]], [run["main_device"]])
        self.assertEqual(
            {c["name"] for c in snapshot["clients"]}, {"com.apple.dock.extra", "Spotlight"}
        )
        host = (folder / "host.txt").read_bytes().splitlines()
        provider = (folder / "provider.txt").read_bytes().splitlines()
        active = ca.records(provider, b"SYSTEM_QUEUE")
        for client in snapshot["clients"]:
            pid = client["pid"]
            (peer,) = [c for c in active if c["client"] == pid]
            self.assertEqual(client["uid"], peer["uid"])
            self.assertTrue(
                any(
                    c["pid"] == pid and c["key"] == 5 and c["result"] == 0
                    for c in run["boot_study"]["opens"]
                )
            )
            slot = peer["slot"]
            (retired,) = [row for row in run["retired_clients"] if row["start"]["slot"] == slot]
            self.assertGreater(retired["start"]["submits"], 0)
            prefix = f"MUX_TRACE slot={slot} ".encode()
            trace = [line[len(prefix) :] for line in host if line.startswith(prefix)]
            (lib,) = ca.records(trace, b"METAL_LIBRARY_REGION")
            self.assertEqual((lib["bytes"], lib["parts"]), (1250960, 20))
            self.assertFalse(ca.records(trace, b"METAL_LAYER_PASS"))
            self.assertTrue(ca.records(trace, b"METAL_VIEW"))
        self.assertEqual(
            read(folder / "client-events.json"), {"boot": run["boot"], "status": 0, "events": []}
        )

    def test_early_start_still_fails(self):
        folder = BASE / "order"
        with self.assertRaisesRegex(ValueError, "早于故障恢复"):
            ca.verify(folder, read(folder / "progress.json"))

    def test_pipeline_and_composition_failures(self):
        diagnosis = BASE / "diagnosis"
        crash = read(diagnosis / "baseline-frames.json")
        self.assertEqual(crash["signal"], "SIGABRT")
        self.assertTrue(
            any(
                frame[0] == "QuartzCore" and "create_pipeline_state" in frame[1]
                for frame in crash["frames"]
            )
        )
        self.assertIn("bytes=0 runtime=0", read(diagnosis / "desc.json")["err"])
        self.assertIn("type=525 bytes=3248", (diagnosis / "biglib-events.txt").read_text("utf8"))
        self.assertIn("METAL_UNSUPPORTED", read(diagnosis / "ops.json")["err"])
        self.assertIn(
            "METAL_MISSING newSamplerStateWithDescriptor:", read(diagnosis / "photo1.json")["err"]
        )
        with Image.open(diagnosis / "photo3/0.png") as frame:
            self.assertEqual(frame.getcolors(), [(640 * 384, (0, 0, 255))])

    def test_reject_wrong_pid_and_missing_layer(self):
        source = BASE / "online"
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            shutil.copytree(source, folder, dirs_exist_ok=True)
            run = read(folder / "stopped.json")
            run["window_server"] = run["ws_after"] = str(
                read(folder / "animation/verified.json")["pid"]
            )
            with self.assertRaises(ValueError):
                ca.verify(folder, run)
            run = read(folder / "stopped.json")
            host = folder / "host.txt"
            data = host.read_bytes()
            changed = data.replace(b"indexed=4 blended=3", b"indexed=4 blended=2", 1)
            self.assertNotEqual(data, changed)
            host.write_bytes(changed)
            run["host_sha256"] = digest(host)
            with self.assertRaises(ValueError):
                ca.verify(folder, run)
            host.write_bytes(data)
            run = read(folder / "stopped.json")
            frame = folder / "animation/0.png"
            with Image.open(frame) as image:
                pixels = image.convert("RGB")
            pixels.putpixel((720, 435), (0, 0, 0))
            pixels.save(frame)
            with self.assertRaisesRegex(ValueError, "VIX"):
                ca.verify(folder, run)

    def test_apple_applications_share_the_display(self):
        import tahoe_depth
        from verify_deferred_metal import verify as hotplug
        from verify_display_transactions import verify as transactions

        folder = BASE / "combined"
        run = read(folder / "stopped.json")
        summary = read(folder / "summary.json")
        self.assertEqual(run["binaries"], read(BASE / "online" / "stopped.json")["binaries"])
        self.assertEqual(hotplug(folder)["entry"], run["main_device"])
        self.assertEqual(json.loads(json.dumps(transactions(folder))), summary["transaction"])
        self.assertEqual(summary["transaction"]["render_queues"], [])
        self.assertEqual(tahoe_depth.verify(folder, run), run["depth_execution"])
        self.assertEqual(verify_view(folder, run), run["view_execution"])
        self.assertEqual(queues(folder, run), run["queue_execution"])
        self.assertEqual(ca.verify(folder, run), read(folder / "animation/verified.json"))
        self.assertEqual(
            set(summary["draws"]),
            {
                "01-primitive",
                "02-argbuffers",
                "03-animation",
                "04-instancing",
                "05-perspective",
                "06-lighting",
            },
        )
        for name in summary["draws"]:
            path = folder if name == "01-primitive" else folder / name
            result = original(folder, name)
            self.assertEqual(json.loads(json.dumps(result)), read(path / "verification.json"))
            self.assertEqual(result["host"]["draws"], summary["draws"][name])
        self.assertEqual(sum(summary["draws"].values()), summary["total"])

    def test_three_routes_match(self):
        def colors(key):
            report = read(BASE / key / "animation/verified.json")
            return [(s["rgb"], s["bgra"]) for s in report["frames"]]

        self.assertEqual(colors("primary"), colors("online"))
        self.assertEqual(colors("primary"), colors("combined"))

    def test_rejected_depth_frames_are_not_certified(self):
        folder = BASE / "depth-rejected"
        failure = read(folder / "05-perspective/pixel.json")
        self.assertEqual([l["rounded"] for l in failure["layers"]], [65127, 65127])
        self.assertEqual(failure["frame"]["rotation_step"], 53)
        self.assertEqual(failure["actual"], failure["layers"][1]["rgb"])
        with self.assertRaisesRegex(ValueError, "CPU"):
            original(folder, "05-perspective")
        with self.assertRaisesRegex(ValueError, "VIX"):
            original(folder, "06-lighting")
        lines = read(folder / "06-lighting/lighting-analysis.json")
        (first,) = [l for l in lines if l["frame"] == 87]
        (second,) = [l for l in lines if l["frame"] == 88]
        self.assertEqual(max(map(int, first["scanlines"])), 356)
        self.assertEqual(min(map(int, second["scanlines"])), 359)
        self.assertEqual(read(folder / "exit.json")["exit"], 1)

    def test_release_on_default_and_primary(self):
        import tahoe_depth

        online = read(BASE / "release-online/stopped.json")
        for key in ("release-online", "release-primary"):
            folder = BASE / key
            run = read(folder / "stopped.json")
            self.assertTrue(run["clean_checkout"])
            self.assertEqual(run["host_binary_sha256"], online["host_binary_sha256"])
            self.assertEqual(run["binaries"], online["binaries"])
            proof = ca.verify(folder, run)
            self.assertEqual(proof, read(folder / "animation/verified.json"))
            self.assertEqual(
                [row["rgb"] for row in proof["frames"]],
                [row["rgb"] for row in read(BASE / "primary/animation/verified.json")["frames"]],
            )
            self.assertEqual(queues(folder, run), run["queue_execution"])
            self.assertEqual(verify_view(folder, run), run["view_execution"])
            self.assertEqual(
                json.loads(json.dumps(original(folder))), read(folder / "verification.json")
            )
            if key == "release-primary":
                result = prelogin(folder)
                self.assertTrue(result["before_login"] and result["before_pipe_open"])
                self.assertEqual(result["entry"], proof["entry"])
                self.assertEqual(result["ws_device_opens"], 0)
                self.assertGreater(result["plugin_refusals"], 0)
                self.assertTrue(graphics(folder)["paired"])
            else:
                self.assertEqual(tahoe_depth.verify(folder, run), run["depth_execution"])
                self.assertEqual(isolated(folder, run), run["isolation_results"])
                summary = read(folder / "summary.json")
                for sample in run["argument_samples"]:
                    self.assertEqual(
                        original(folder, sample)["host"]["draws"], summary["draws"][sample]
                    )
                self.assertEqual(sum(summary["draws"].values()), summary["total"])

    def test_retired_queues_do_not_count_as_window_server(self):
        from tahoe_prelogin import retired_clients

        folder = BASE / "release-primary"
        run = read(folder / "stopped.json")
        peers = retired_clients(folder, run)
        self.assertEqual(run["retired_clients"], peers)
        self.assertEqual({p["name"] for p in peers}, {"com.apple.dock.extra", "Spotlight"})
        for p in peers:
            self.assertNotEqual(p["start"]["client"], int(run["window_server"]))
            self.assertEqual(p["activity"]["layers"], 0)
            self.assertEqual(p["activity"]["draws"], 0)
            self.assertEqual(p["activity"]["completed"], p["start"]["submits"])
            self.assertEqual(p["activity"]["empty"], p["activity"]["completed"])
            self.assertEqual(p["activity"]["gpu_ns"], 0)
            self.assertEqual(p["activity"]["libraries"], 1)
        changed = [p | {"uid": 88} for p in run["live_clients"]]
        with self.assertRaises(ValueError):
            retired_clients(folder, run | {"live_clients": changed})
