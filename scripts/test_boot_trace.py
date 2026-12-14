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
                for second in (55, 56, 70, 100, 115):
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
