"""区分临时图形控制节点、系统配对和实际的渲染队列。"""

import unittest
from pathlib import Path
from unittest.mock import patch

from tahoe_catalog import DEFERRED, validate_access
from tahoe_graphics_control import parse_tree, registrations
from tahoe_system_metal import remove_files

BASE = Path(__file__).resolve().parents[1] / "evidence/2026-12-14"


class Control(unittest.TestCase):
    def test_plugin_cleanup_is_scoped_to_withdrawn_node(self):
        for mode, withdrawn, expected in [
            ("control-metal", True, 123),
            ("control-metal", False, None),
            ("rematch-metal", True, None),
        ]:
            state = {"defer": mode, "withdrawn": withdrawn, "node": {"IORegistryEntryID": 123}}
            with patch("tahoe_system_metal.wait_node", side_effect=ValueError("stop")) as wait:
                with self.assertRaisesRegex(ValueError, "stop"):
                    remove_files(None, None, [], {}, state)
                wait.assert_called_once_with(None, None, retiring=expected)

    def test_previous_registration(self):
        text = (BASE / "depth/primary/boot/display-service.txt").read_text("utf8")
        pci = 0x100000242
        self.assertEqual(
            registrations(text, 203, pci),
            [{"pci": pci, "accel": 4294968499, "agdc": 0, "fb0:0": 4294968451}],
        )
        self.assertFalse(registrations(text, 202, pci))

    def test_incomplete_pair(self):
        lines = "WindowServer[203:123] (reg) gpu 0xf9ce flags 0x10\ngpu 0xf9ce pci 0x11\ngpu 0xf9ce agdc 0x22\ngpu 0x0111 accel 0x33\ngpu 0xf9ce fb0:0 0x44\n"
        self.assertEqual(registrations(lines, 203, 17), [{"pci": 17, "agdc": 34}])
        self.assertFalse(registrations(lines, 203, 18))
        with self.assertRaises(ValueError):
            registrations(lines.replace("0x0111 accel", "0xf9ce agdc"), 203, 17)

    def test_telemetry_mode(self):
        mode = DEFERRED["control-metal"]
        snap = {
            "version": 1,
            "entry": 5,
            "mode": mode,
            "events": 4,
            "dropped": 0,
            "pending": 0,
            "pipe_attempts": 0,
            "rows": [
                {"kind": 17, "key": 1, "pid": 0, "result": 0, "first": 1, "count": 3},
                {"kind": 18, "key": 3, "pid": 0, "result": 0, "first": 2, "count": 1},
            ],
        }
        validate_access(snap, 5, mode)
        snap["mode"] = DEFERRED["rematch-metal"]
        with self.assertRaises(ValueError):
            validate_access(snap, 5, snap["mode"])

    def test_topology(self):
        def node(cls, index, *children, **fields):
            return {
                "IOObjectClass": cls,
                "IORegistryEntryID": index,
                "IORegistryEntryChildren": list(children),
                **fields,
            }

        control = node("JKVgpuDeviceControl", 4, JKFramebufferID=3, JKAcceleratorID=5)
        accel = node(
            "JKVgpuPublished", 5, IOAccelIndex=0, JKPublicationMode=DEFERRED["control-metal"]
        )
        fb = node(
            "VMwareFramebuffer", 3, IOAccelIndex=0, IOAccelTypes="IOService:/test/JKVgpuPublished"
        )
        pci = node("IOPCIDevice", 1, node("VMwareGfx", 2, fb), control, accel)
        pci.update(
            {
                "vendor-id": bytes.fromhex("ad150000"),
                "device-id": bytes.fromhex("05040000"),
                "class-code": bytes.fromhex("00000300"),
            }
        )
        self.assertEqual(parse_tree([pci], control)["framebuffer"], 3)
        with self.assertRaises(ValueError):
            parse_tree([pci], control | {"JKAcceleratorID": 9})
        with self.assertRaises(ValueError):
            parse_tree([pci | {"vendor-id": b"\0" * 4}], control)
        with self.assertRaises(ValueError):
            parse_tree([pci, pci], control)


if __name__ == "__main__":
    unittest.main()
