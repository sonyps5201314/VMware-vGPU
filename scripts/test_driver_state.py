"""复用真实加载记录，防止把磁盘版本、已批准版本与当前运行版本混淆。"""

import json
import unittest
from pathlib import Path

from driver_state import attached_node, decide, identity, load_result, validate_window

DATA = Path(__file__).resolve().parents[1] / "evidence/2026-12-13/kext-probe"
NAME = "local.jk.JKLoadProbe"


def evidence(name):
    return json.loads((DATA / (name + ".json")).read_bytes())


class DriverStateTests(unittest.TestCase):
    def test_log_only_update_needs_runtime_proof(self):
        record = evidence("cua-approval")
        uuid = record["target"]["uuid"]
        self.assertNotEqual(uuid, record["prior"]["disk"])
        self.assertEqual(record["target"]["version"], record["prior"]["package"]["version"])
        self.assertEqual(
            record["target"]["sha256"]["Contents/Info.plist"],
            record["prior"]["package"]["sha256"]["Contents/Info.plist"],
        )
        request = record["request"]
        state = load_result(request["rc"], request["output"])
        self.assertEqual(state, "awaiting_approval")
        last = {"state": state, "boot": record["boot"], "target": uuid}
        for observation, expected in (
            ("after_request", "awaiting_approval"),
            ("after_cua_authentication", "awaiting_restart"),
            ("after_reboot", "ready_to_load"),
            ("final", "running"),
        ):
            self.assertEqual(decide(uuid, record[observation], last), expected)
        self.assertTrue(any("JKLoadProbe CUA approval check 20261213" in s for s in record["log"]))

    def test_live_attachment_needs_matching_parent_and_properties(self):
        def node(name, ident):
            return {
                "IOObjectClass": name,
                "IORegistryEntryName": name,
                "IORegistryEntryID": ident,
                "CFBundleIdentifier": "local.jk." + name,
                "JKWindowSize": 393216,
                "JKWindowABI": 1,
            }

        name = "JKVgpuMetal"
        base = node("JKVgpuBridge", 10)
        current = dict(node(name, 12), IOProviderClass="JKVgpuBridge")
        base["IORegistryEntryChildren"] = [node("JKVgpuAccelerator", 11), current]
        self.assertEqual(attached_node([base], current, name)["entry"], 12)
        for values in (
            [],
            [current, current],
            [dict(current, IORegistryEntryID=13)],
            [dict(current, JKWindowSize=4096)],
            [dict(current, IOProviderClass="IOResources")],
            [dict(current, CFBundleIdentifier="local.jk.JKVgpuAccelerator")],
        ):
            with self.assertRaises(ValueError):
                attached_node(base, values, name)
        with self.assertRaises(ValueError):
            attached_node(dict(base, IORegistryEntryChildren=[]), current, name)

    def setUp(self):
        self.raw = evidence("mounted-reinstall")
        self.old = self.raw["code-only"]["verified"]["uuid"]
        self.new = self.raw["version-only"]["verified"]["uuid"]

    def sample(self, key):
        return {
            "boot": "before",
            "disk": self.raw[key]["installed"]["uuid"],
            "loaded": identity(self.raw["loaded_after_" + key]["stdout"], NAME),
            "aux": identity(self.raw["aux_after_" + key]["stdout"], NAME),
        }

    def test_same_file_reinstall(self):
        self.assertEqual(decide(self.old, self.sample("code-only")), "running")

    def test_pending_across_reboot(self):
        obs = self.sample("version-only")
        self.assertEqual(obs["aux"], self.old)
        req = self.raw["version-only_load"]
        last = {
            "target": self.new,
            "boot": obs["boot"],
            "state": load_result(req["code"], req["stderr"]),
        }
        self.assertEqual(decide(self.new, obs, last), "awaiting_approval")
        self.assertEqual(decide(self.new, dict(obs, boot="after"), last), "awaiting_approval")
        obs["aux"] = self.new
        self.assertEqual(decide(self.new, obs, last), "awaiting_restart")
        obs["boot"] = "after"
        self.assertEqual(decide(self.new, obs, last), "ready_to_load")
        obs["loaded"] = self.new
        self.assertEqual(decide(self.new, obs, last), "running")

    def test_approved_did_not_start(self):
        data = evidence("approved-code-only")
        obs = {
            "boot": "a",
            "disk": self.old,
            "aux": identity(data["aux_approved"]["stdout"], NAME),
            "loaded": identity(data["loaded_before"]["stdout"], NAME),
        }
        self.assertEqual(decide(self.old, obs), "ready_to_load")
        obs["loaded"] = identity(data["loaded_after"]["stdout"], NAME)
        self.assertEqual(decide(self.old, obs), "running")

    def test_no_duplicate_on_uncertain_result(self):
        obs = dict(self.sample("version-only"), aux=self.new)
        for state in ("submitting", "load_requested", "signature_rejected", "request_failed"):
            last = {"target": self.new, "boot": obs["boot"], "state": state}
            self.assertEqual(decide(self.new, obs, last), state)
        self.assertEqual(
            load_result(29, evidence("sip-on")["load"]["stderr"]), "signature_rejected"
        )
        self.assertEqual(load_result(0, ""), "load_requested")
        self.assertEqual(load_result(27, "other"), "request_failed")

    def test_old_runtime_never_passes(self):
        obs = self.sample("version-only")
        self.assertEqual(decide(self.new, dict(obs, loaded=self.old)), "old_driver_running")
        self.assertEqual(decide(self.new, dict(obs, loaded=self.new)), "runtime_mismatch")
        self.assertEqual(decide(self.new, dict(obs, disk=self.old)), "different_file")
        self.assertEqual(decide(self.new, dict(obs, disk=None)), "absent")

    def test_exact_bundle_only(self):
        line = self.raw["loaded_after_code-only"]["stdout"]
        self.assertIsNone(identity(line.replace(NAME, NAME + "Extra"), NAME))
        with self.assertRaises(ValueError):
            identity(line + "\n" + line, NAME)
        with self.assertRaises(ValueError):
            identity(NAME, NAME)

    def test_heap_control_cannot_pass_iokit(self):
        control = "WINDOW mode=ram commands=96 checked=3145728 gpu_ns=900256\nRGFXPASS\n"
        host = "RGFX05 created=2 slots=2 submits=96 upload=65536 readback=3145728"
        self.assertEqual(validate_window("ram", control, host)["commands"], 96)
        with self.assertRaises(ValueError):
            validate_window("iokit", control, host)
        expected = control.replace("ram", "iokit")
        with self.assertRaises(ValueError):
            validate_window("iokit", expected, host)
        expected += "IOKit ABI=1 bytes=393216\n"
        self.assertEqual(validate_window("iokit", expected, host)["mode"], "iokit")
        with self.assertRaises(ValueError):
            validate_window("iokit", expected, host.replace("96", "95"))
        with self.assertRaises(ValueError):
            validate_window("iokit", expected.replace("900256", "0"), host)


if __name__ == "__main__":
    unittest.main()
