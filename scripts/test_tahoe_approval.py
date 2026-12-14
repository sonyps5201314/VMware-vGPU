"""用实机表单结构回放更新、拒绝错误目标及断点恢复。"""

import json
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import tahoe_approval as approval
from tahoe_driver import driver_connection, retained_catalog

BUNDLE = "local.jk.JKVgpuCatalog"
SPEC = {"uuid": "new", "version": "1.13.0"}
OBS = {"boot": "same", "disk": "new", "aux": "old", "package": SPEC, "loaded": None}
REQUEST = {
    "boot": "same",
    "target": "new",
    "state": "awaiting_approval",
    "code": 27,
    "detail": f"Extension with identifiers {BUNDLE} not approved to load. Please approve using System Settings.\n",
}
PROMPT = '  - AXStaticText = "来自开发者“Unidentified - JKVgpuCatalog”的系统软件已经更新。"\n'
SHEET = """- [0] AXSheet [actions=[raise]]
  - AXStaticText = "“隐私与安全性”正在尝试修改你的系统设置。"
  - AXStaticText = "输入密码允许此操作。"
  - [1] AXTextField = "jk" [actions=[confirm]]
  - [22] AXTextField "密码" = "密码" [actions=[confirm]]
  - [3] AXButton "取消" [actions=[press]]
  - [29] AXButton "修改设置" [actions=[press]]
"""


class Connection(unittest.TestCase):
    @patch("tahoe_cua.CONFIG")
    def test_deploy_from_local_config(self, config):
        key = "SHA256:" + "A" * 43
        config.exists.return_value = True
        config.read_bytes.return_value = json.dumps({"user": "test", "host_key": key}).encode()
        self.assertEqual(driver_connection(None, None), ("test", key))
        with self.assertRaises(ValueError):
            driver_connection("someone", None)
        with self.assertRaises(ValueError):
            driver_connection(None, key)
        config.read_bytes.return_value = b'{"user":"test","host_key":"invalid"}'
        with self.assertRaises(ValueError):
            driver_connection(None, None)
        config.exists.return_value = False
        with self.assertRaises(ValueError):
            driver_connection(None, None)

    @patch("tahoe_cua.CONFIG")
    def test_explicit_connection(self, config):
        key = "SHA256:" + "B" * 43
        self.assertEqual(driver_connection("test", key), ("test", key))
        config.read_bytes.assert_not_called()


class Replay:
    def __init__(self):
        self.info = {"version": "0.73.7"}
        self.stage = 0
        self.count = 0
        self.actions = []

    def initialize(self):
        pass

    def close(self):
        pass

    def call(self, name, **args):
        if name == "list_windows":
            panel = {"app_name": "系统设置", "pid": 433, "window_id": 11, "title": "隐私与安全性"}
            wins = [panel]
            if self.stage == 1:
                wins.extend(
                    [panel | {"pid": 944, "title": ""}, panel | {"window_id": 52, "title": ""}]
                )
            return {"windows": wins}
        if name == "get_window_state":
            self.count += 1
            trees = {
                "系统软件": PROMPT,
                "允许": '  - [103] AXPopUpButton "允许以下来源的应用程序"\n  - [108] AXButton (允许) [actions=[press]]\n',
                "重新启动": "- AXStaticText = 需要重新启动才能使用新的系统扩展。\n  - [77] AXButton (重新启动) [actions=[press]]\n",
                None: SHEET,
            }
            return dict(**args, snapshot_id=str(self.count), tree_markdown=trees[args.get("query")])
        assert name == "run_steps"
        for step in args["steps"]:
            snap, row = step["args"]["element_token"].split(":")
            assert int(snap) == self.count
            self.actions.append((args["pid"], args["window_id"], step["tool"], row))
        self.stage += 1
        return {"executed": len(args["steps"])}


class TestApproval(unittest.TestCase):
    def test_real_approval(self):
        root = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/cua-release"

        def read(name):
            return json.loads((root / (name + ".json")).read_bytes())

        start, dialog, end = (read(n) for n in ("installed", "dialog", "resumed"))
        self.assertEqual(dialog["approval"]["stage"], "matched")
        for key in ("pid", "window", "cua"):
            self.assertEqual(dialog["approval"][key], end["approval"][key])
        self.verify_update(start, end, read("loaded"))

    def test_catalog_repeat(self):
        root = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/cua-deploy"
        initial = json.loads((root / "deploy.json").read_bytes())
        same = json.loads((root / "repeat.json").read_bytes())
        self.assertEqual(initial["target"], same["target"])
        (one,) = same["observations"]
        self.assertEqual(one["state"], "running")
        self.assertEqual({one[k] for k in ("disk", "aux", "loaded")}, {same["target"]["uuid"]})
        self.assertEqual(same["target"], same["build"])
        self.assertEqual(one["package"], same["target"])
        for action in ("approval", "restart_requested", "unload", "request"):
            self.assertNotIn(action, same)

    def test_uninterrupted_update(self):
        root = Path(__file__).resolve().parents[1] / "evidence/2026-12-14/cua-deploy"
        report = json.loads((root / "deploy.json").read_bytes())
        self.assertEqual(report["action"], "deploy")
        self.assertTrue(report["clean_checkout"] and report["restart_requested"])
        self.verify_update(report, report, json.loads((root / "loaded.json").read_bytes()))

    def verify_update(self, start, end, loaded):
        old = start["retained"]["observation"]
        unload = start["retained"]["unload"]
        self.assertTrue(retained_catalog(unload["code"], unload["detail"], old, old["package"]))
        self.assertEqual(start["build"], end["target"])
        self.assertEqual(start["unload"]["code"], 0)
        approved = end["approval"]
        self.assertEqual(approved["stage"], "restarting")
        self.assertNotEqual(approved["sheet"], approved["window"])
        before = approved["before_restart"]
        self.assertTrue(approval.pending(start["request"], before, BUNDLE, end["target"]))
        self.assertEqual(before["boot"], start["restart_boot"])
        self.assertEqual(before["disk"], before["aux"])
        current = end["observations"][-1]
        self.assertEqual(len({old["boot"], before["boot"], current["boot"]}), 3)
        self.assertEqual(current["state"], "running")
        self.assertEqual({current[k] for k in ("disk", "aux", "loaded")}, {end["target"]["uuid"]})
        self.assertEqual(end["registry"]["parent"], end["backend_registry"]["parent"])
        self.assertEqual(loaded["boot"], current["boot"])
        self.assertEqual(loaded["drivers"]["catalog"] | {"state": "running"}, current)

    def test_ssh_before_login(self):
        guest = SimpleNamespace(ssh=None, read=lambda *_: "jk")
        with (
            patch.object(
                approval, "console_ready", side_effect=[ValueError("尚未登录"), None, None]
            ),
            patch.object(approval, "Desktop") as desktop,
        ):
            self.assertIsNone(approval.ready_desktop(guest, "jk"))
            desktop.assert_not_called()
            desktop.return_value.initialize.side_effect = [ValueError("远端 CUA 退出"), None]
            self.assertIsNone(approval.ready_desktop(guest, "jk"))
            desktop.return_value.close.assert_called_once()
            self.assertIs(approval.ready_desktop(guest, "jk"), desktop.return_value)

    def test_retained_catalog(self):
        current = OBS | {"aux": "new", "loaded": "new"}
        msg = "Kernel request failed: (libkern/kext) kext is in use or retained (cannot unload) (-603946984)\n"
        self.assertTrue(retained_catalog(71, msg, current, SPEC))
        for code, detail in ((0, msg), (71, "other"), (71, msg + "other")):
            self.assertFalse(retained_catalog(code, detail, current, SPEC))
        for key in ("disk", "aux", "package", "loaded"):
            self.assertFalse(retained_catalog(71, msg, current | {key: None}, SPEC))

    def test_target(self):
        self.assertTrue(approval.pending(REQUEST, OBS, BUNDLE, SPEC))
        for bad in (
            {"loaded": "new"},
            {"disk": "other"},
            {"boot": "other"},
            {"package": SPEC | {"version": "1"}},
        ):
            self.assertFalse(approval.pending(REQUEST, OBS | bad, BUNDLE, SPEC))
        for bad in (
            {"code": 0},
            {"detail": ""},
            {"target": "old"},
            {"detail": REQUEST["detail"].replace(BUNDLE, BUNDLE + "Other")},
        ):
            self.assertFalse(approval.pending(REQUEST | bad, OBS, BUNDLE, SPEC))

    def test_controls(self):
        for tree in [PROMPT * 2, PROMPT.replace("Catalog", "Metal"), ""]:
            with self.assertRaises(ValueError):
                approval.check_prompt(tree, "JKVgpuCatalog")
        for tree in [
            SHEET.replace("jk", "someone"),
            SHEET.replace("AXSheet", "AXWindow"),
            SHEET.replace("修改设置", "取消"),
            SHEET + SHEET,
        ]:
            with self.assertRaises(ValueError):
                approval.sheet_tokens({"tree_markdown": tree, "snapshot_id": "s"}, "jk")

    def run_flow(self, ui, req, after):
        guest = SimpleNamespace(
            login=object(),
            ssh=None,
            observe=lambda *_: after,
            read=lambda path, *_: (
                "jk"
                if path.endswith("stat")
                else "/System/Applications/System Settings.app/Contents/MacOS/System Settings"
            ),
        )
        with (
            patch.object(approval, "Desktop", return_value=ui),
            patch.object(approval, "console_ready"),
            patch("builtins.print"),
        ):
            approval.approve(
                guest,
                None,
                "jk",
                "JKVgpuCatalog",
                BUNDLE,
                SPEC,
                req,
                OBS,
                float("inf"),
                lambda: None,
            )

    def test_approved_once(self):
        ui = Replay()
        req = REQUEST.copy()
        self.run_flow(ui, req, OBS | {"aux": "new"})
        self.run_flow(ui, req, OBS | {"aux": "new"})
        self.assertEqual(
            ui.actions,
            [
                (433, 11, "click", "108"),
                (433, 52, "set_value", "22"),
                (433, 52, "click", "29"),
                (433, 11, "click", "77"),
            ],
        )
        self.assertEqual(req["approval"]["stage"], "restarting")

    def test_resume_after_confirm(self):
        ui = Replay()
        req = REQUEST.copy()
        with self.assertRaises(ValueError):
            self.run_flow(ui, req, OBS | {"loaded": "old"})
        self.assertEqual(req["approval"]["stage"], "confirmed")
        self.assertEqual(len(ui.actions), 3)
        self.run_flow(ui, req, OBS | {"aux": "new"})
        self.assertEqual(len(ui.actions), 4)

    def test_resume_pending_sheet(self):
        ui = Replay()
        ui.stage = 1
        req = REQUEST | {"approval": {"stage": "matched", "pid": 433, "window": 11}}
        self.run_flow(ui, req, OBS | {"aux": "new"})
        self.assertEqual([a[2] for a in ui.actions], ["set_value", "click", "click"])

    def test_transient_window(self):
        class Animation(Replay):
            extra = True

            def call(self, name, **args):
                result = super().call(name, **args)
                if name == "list_windows" and self.stage == 1 and self.extra:
                    self.extra = False
                    result["windows"].append(result["windows"][-1] | {"window_id": 53})
                return result

        ui = Animation()
        with patch.object(approval.time, "sleep"):
            self.run_flow(ui, REQUEST.copy(), OBS | {"aux": "new"})
        self.assertFalse(ui.extra)
        self.assertEqual(len(ui.actions), 4)
