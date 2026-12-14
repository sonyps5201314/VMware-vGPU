"""验证专用测试机调试通道的范围、引导边界和内核符号判据。"""

import json
import plistlib
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import tahoe_debug as debug
import tahoe_symbols as symbols

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/boot-trace"


class BootTrace(unittest.TestCase):
    def test_oc_parameters(self):
        data = {
            "Misc": {"Serial": {"Init": True}, "Debug": {"Target": 0, "DisplayLevel": 0}},
            "NVRAM": {
                "Add": {debug.GUID: {"boot-args": "keepsyms=1"}},
                "Delete": {debug.GUID: ["boot-args"]},
            },
        }
        changed = debug.boot_config(plistlib.dumps(data))
        check = plistlib.loads(changed)
        self.assertEqual(
            check["NVRAM"]["Add"][debug.GUID]["boot-args"], "keepsyms=1 -v serial=1 debug=0x8"
        )
        self.assertEqual(check["Misc"]["Debug"], {"Target": 9, "DisplayLevel": 0x80000042})
        with self.assertRaises(ValueError):
            debug.boot_config(changed)

    def test_vmx_roundtrip(self):
        vmx = (
            'serial0.present = "FALSE"\nserial0.startConnected = "FALSE"\n'
            'serial0.fileType = "file"\nserial0.fileName = "serial.log"\n'
            'answer.msg.serial.file.open = "Replace"\nguestOS = "darwin24-64"\n'
            'displayName = "VMware-vGPU-Tahoe26"\nfirmware = "efi"\n'
            'usb_xhci:0.fileName = "opencore-000021.vmdk"\nsata0:0.fileName = "macos-000021.vmdk"\n'
            'sata0:2.fileName = "Tahoe-Probe.iso"\nsata0:2.deviceType = "cdrom-image"\n'
        )
        cfg = debug.settings(vmx)
        changed = debug.edit_vmx(vmx, False, cfg)
        self.assertEqual(debug.settings(changed)["debugstub.listen.guest64.remote"], "FALSE")
        self.assertEqual(debug.edit_vmx(changed, True, cfg), vmx)
        with self.assertRaises(ValueError):
            debug.edit_vmx(changed.replace("48864", "48865"), True, cfg)
        with self.assertRaises(ValueError):
            debug.edit_vmx(vmx.replace("VMware-vGPU-Tahoe26", "unrelated"), False, cfg)

    def test_endpoint(self):
        valid = {"State": "Listen", "OwningProcess": 43, "LocalAddress": "127.0.0.1"}
        self.assertEqual(debug.verify_endpoint(43, [valid]), ["127.0.0.1"])
        for extra in ({"State": "Established"}, {"OwningProcess": 44}, {"LocalAddress": "0.0.0.0"}):
            with self.assertRaises(ValueError):
                debug.verify_endpoint(43, [valid, valid | extra])

    def test_current_boot_only(self):
        init = b"#[EB|LOG:INIT] 2026-12-14T00:00:00\r\n"
        handoff = b"#[EB|LOG:HANDOFF TO XNU]\n"
        first = init + handoff + b"KASLR slide: 0x6000000 dynamic\nJKVgpuCatalog ABI 1 ready\n"
        self.assertIn("catalog", debug.markers(first)["offsets"])
        self.assertNotIn("slide", debug.markers(first + init))
        self.assertNotIn("catalog", debug.markers(first + init + handoff)["offsets"])

    def test_only_exactly_bounded_kernel_symbols(self):
        self.assertEqual(list(symbols.boundaries(b"\x81\x01\x03\0")), [129, 132])
        with self.assertRaises(ValueError):
            list(symbols.boundaries(b"\x81"))
        record = {
            "text": [0, 80],
            "base": 100,
            "starts": [0, 20, 40],
            "names": {"0": "foo", "40": "bar"},
            "has_function_starts": True,
            "uuid": "U",
        }
        index = {
            "images": {"com.apple.kernel": record, "driver": record | {"base": 200}},
            "modules": {},
        }
        self.assertEqual(symbols.lookup(118, index, True)["symbol"], "foo")
        self.assertNotIn("symbol", symbols.lookup(120, index, True))
        self.assertEqual(symbols.lookup(180, index, True), {})
        self.assertEqual(symbols.lookup(241, index, False), {})

    def test_wait_never_resets(self):
        with (
            patch.object(debug, "VM") as vm,
            patch.object(debug, "current_console", return_value={"efi": "old"}),
            patch.object(
                debug, "settings", return_value={k.lower(): v for k, v in debug.CHANGES.items()}
            ),
            patch.object(debug, "VMX"),
            patch.object(debug, "sample") as sample,
            patch.object(debug, "describe"),
            patch.object(debug.time, "monotonic", return_value=0) as now,
        ):
            vm.__truediv__.return_value.is_file.return_value = True
            watch = debug.BootWatch(Path("test"))
            now.return_value = 50
            watch.poll()
            sample.assert_not_called()
            with patch.object(debug, "current_console", return_value={"efi": "new", "offsets": {}}):
                for second in (55, 56, 70, 100, 115, 130):
                    now.return_value = second
                    watch.poll()
            self.assertEqual(sample.call_count, 3)

    def test_firmware_sample_keeps_index(self):
        with (
            tempfile.TemporaryDirectory() as directory,
            patch.object(debug, "VM") as vm,
            patch.object(debug, "VMX"),
            patch.object(debug, "current_console", return_value={"efi": "new"}),
            patch.object(
                debug, "settings", return_value={k.lower(): v for k, v in debug.CHANGES.items()}
            ),
            patch.object(debug, "save_index", return_value={"boot": "new"}),
            patch.object(debug, "decode") as decode,
        ):
            vm.__truediv__.return_value.is_file.return_value = True
            watch = debug.BootWatch(Path(directory))
            watch.folder.mkdir()
            for name, meta in [
                ("firmware", {}),
                ("kernel", {"boot_time": "new", "slide": "0x100000"}),
            ]:
                (watch.folder / (name + ".txt")).write_text("record", encoding="utf8")
                (watch.folder / (name + ".json")).write_text(
                    json.dumps({"detached": True, "console": meta}), encoding="utf8"
                )
            self.assertEqual(watch.refresh(None)["boot"], "new")
            decode.assert_called_once_with(watch.folder / "kernel.json")

    def test_real_boot_markers_and_stacks(self):
        slides = set()
        for phase in ("cold", "warm", "control-boot"):
            folder = BASE / phase
            sample = json.loads((folder / "sample.json").read_bytes())
            layout = json.loads((folder / "layout.json").read_bytes())
            trace = json.loads((folder / "frames.json").read_bytes())
            self.assertTrue(sample["detached"] and trace["same_boot"])
            self.assertEqual(sample["raw_sha256"], debug.digest(folder / "sample.txt"))
            self.assertEqual(layout["boot"], trace["boot"])
            self.assertEqual(layout["kernel_uuid"], trace["kernel_uuid"])
            self.assertEqual(layout["boot_time"], sample["console"]["boot_time"])
            kernel = layout["images"]["com.apple.kernel"]
            self.assertEqual(kernel["collection_base"] - kernel["file_base"], 0xE8000)
            slides.add(sample["console"]["slide"])
            self.assertEqual(len(trace["cpus"]), 4)
            for cpu in trace["cpus"]:
                self.assertEqual(
                    [r["symbol"] for r in cpu["trace"]],
                    ["_machine_idle", "_processor_idle", "_idle_thread", "_call_continuation"],
                )
                for i, frame in enumerate(cpu["trace"]):
                    self.assertEqual(frame["basis"], "function_start")
                    self.assertEqual(
                        int(frame["address"], 16)
                        - int(sample["console"]["slide"], 16)
                        - kernel["base"]
                        - int(i > 0),
                        int(frame["offset"], 16),
                    )
            markers = sample["console"]["offsets"]
            self.assertLess(markers["handoff"], markers["kernel"])
            self.assertLess(markers["cpu"], markers["catalog"])
        self.assertEqual(len(slides), 3)

    def test_deploy_and_pre_kernel_capture(self):
        folder = BASE / "upgrade-141"
        release = json.loads((folder / "passed.json").read_bytes())
        (capture,) = (folder / "debug").glob("*[0-9].json")
        record = json.loads(capture.read_bytes())
        self.assertTrue(record["detached"])
        self.assertNotIn("slide", record["console"])
        self.assertEqual(len(record["threads"]), 4)
        self.assertTrue(all(cpu["end"] == "outside-kernel" for cpu in record["threads"]))
        self.assertEqual(release["observations"][-1]["loaded"], release["target"]["uuid"])
        self.assertEqual(
            release["observations"][-1]["boot"],
            json.loads((folder / "debug/loaded.json").read_bytes())["boot"],
        )

    def test_system_pair_is_not_compositor(self):
        from tahoe_graphics_control import verify
        from verify_deferred_metal import verify as hotplug
        from verify_display_transactions import verify as transactions

        folder = BASE / "primary"
        proof = verify(folder)
        self.assertEqual(proof, json.loads((folder / "control.json").read_bytes()))
        self.assertTrue(proof["paired"])
        self.assertGreater(proof["ws_display_reads"], 0)
        self.assertGreater(proof["ws_associations"], 0)
        self.assertEqual(proof["ws_device_opens"], 0)
        self.assertGreater(proof["software_events"], 0)
        self.assertEqual(
            json.loads((folder / "summary.json").read_bytes()),
            {"notification": hotplug(folder), "display": transactions(folder)},
        )

    def test_automatic_attach_before_console(self):
        folder = BASE / "primary/debug"
        session = json.loads((folder / "loaded.json").read_bytes())
        traces = list(folder.glob("*.frames.json"))
        self.assertGreaterEqual(len(traces), 2)
        for path in traces:
            trace = json.loads(path.read_bytes())
            rec = path.with_suffix("").with_suffix(".json")
            sample = json.loads(rec.read_bytes())
            self.assertTrue(sample["detached"] and trace["same_boot"])
            self.assertEqual(session["boot"], trace["boot"])
            self.assertEqual(session["console"]["boot_time"], sample["console"]["boot_time"])
            self.assertEqual(len(trace["cpus"]), 4)
            self.assertEqual(sample["raw_sha256"], debug.digest(rec.with_suffix(".txt")))
            self.assertEqual(set(sample["bind"]), {"::1", "127.0.0.1"})

    def test_mixed_capture_is_rejected(self):
        import re

        from PIL import Image, ImageChops
        from verify_metalcpp_triangle import depth_frame

        earlier = BASE / "retained/06-lighting"
        later = BASE / "partial-frame/06-lighting"
        pattern = rb"^LAYER_COPY surface=(\d+) bytes=4194304 sha256=([0-9a-f]{64})$"
        first, second = [
            re.findall(pattern, (p / "client.txt").read_bytes(), re.MULTILINE)
            for p in (earlier, later)
        ]
        self.assertEqual((len(first), len(second)), (176, 178))
        self.assertEqual([v for _, v in first], [v for _, v in second[:176]])
        with Image.open(earlier / "frame.png") as a, Image.open(later / "frame.png") as b:
            self.assertEqual(depth_frame(a, first)["rotation_step"], 61)
            with self.assertRaises(ValueError):
                depth_frame(b, second)
            diff = ImageChops.difference(a, b)
            self.assertEqual(diff.getbbox(), (214, 210, 767, 252))
            self.assertEqual(sum(x != (0, 0, 0) for x in diff.get_flattened_data()), 4481)

    def test_observe_progress_before_attaching(self):
        info = {"efi": "old"}
        with (
            patch.object(debug, "VM") as vm,
            patch.object(debug, "current_console", side_effect=lambda: info),
            patch.object(
                debug, "settings", return_value={k.lower(): v for k, v in debug.CHANGES.items()}
            ),
            patch.object(debug, "VMX"),
            patch.object(debug, "sample") as sample,
            patch.object(debug, "describe"),
            patch.object(debug.time, "monotonic", return_value=0) as now,
        ):
            vm.__truediv__.return_value.is_file.return_value = True
            watch = debug.BootWatch(Path("test"))
            info.update(efi="new")
            for second, port in [(50, 0), (91, 0), (94, 1), (133, 2)]:
                info["sata_ports"] = port
                now.return_value = second
                watch.poll()
            info["offsets"] = {"kernel": 80, "root": 100}
            for second in (165, 230, 269):
                now.return_value = second
                watch.poll()
            sample.assert_not_called()
            now.return_value = 270
            watch.poll()
            sample.assert_called_once()
            info["sata_ports"] = 3
            for second in (271, 320):
                now.return_value = second
                watch.poll()
            sample.assert_called_once()

    def test_timed_out_sample_has_a_record(self):
        import subprocess

        with (
            tempfile.TemporaryDirectory() as directory,
            patch.object(debug, "endpoint", return_value={"pid": 3}),
            patch.object(debug, "current_console", return_value={"efi": "test"}),
            patch.object(Path, "is_file", return_value=True),
            patch.object(
                debug.subprocess,
                "run",
                side_effect=subprocess.TimeoutExpired("gdb", 25, output=b"partial", stderr=b"test"),
            ),
        ):
            with self.assertRaises(subprocess.TimeoutExpired):
                debug.sample(Path(directory))
            (path,) = Path(directory).glob("*.json")
            item = json.loads(path.read_bytes())
            self.assertFalse(item["detached"])
            self.assertEqual(item["timeout_seconds"], 25)
            self.assertEqual(path.with_suffix(".txt").read_bytes(), b"partialtest")
