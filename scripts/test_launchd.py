"""验证图形与控制端点的独立权限及系统域接入约束。"""

import stat
import unittest
from types import SimpleNamespace
from unittest.mock import Mock

from tahoe_launchd import (
    CONTROL,
    EXE,
    ROOT,
    check_acl,
    manifest,
    owned,
    sockets,
    verify_process,
)


class LaunchTests(unittest.TestCase):
    def test_endpoints_and_account(self):
        cfg = {"peer": "192.168.1.2", "host_ip": "192.168.1.1"}
        spec = manifest("alice", 0x102030405, cfg, 4)
        self.assertEqual(spec["UserName"], "alice")
        self.assertEqual(
            spec["ProgramArguments"], [EXE, cfg["peer"], cfg["host_ip"], "4", "--launchd"]
        )
        self.assertNotIn("KeepAlive", spec)
        self.assertNotIn("RunAtLoad", spec)
        self.assertEqual(
            sockets(0x102030405), {"Control": CONTROL, "Graphics": ROOT + "/gpu-102030405.sock"}
        )
        for role, path in sockets(0x102030405).items():
            self.assertEqual(
                spec["Sockets"][role],
                {"SockPathName": path, "SockType": "stream", "SockPathMode": 0o600},
            )
        for username in ["root", "", "a:b", "name/user", "_windowserver"]:
            with self.assertRaises(ValueError):
                manifest(username, 1, cfg, 1)
        for entry, slots in [(1, 0), (1, 5), (-1, 1), (0, 1), (1 << 64, 1)]:
            with self.assertRaises(ValueError):
                manifest("alice", entry, cfg, slots)

    def test_control_never_grants_the_display_account(self):
        user = " 0: user:alice allow read,write"
        display = " 1: user:_windowserver allow read,write"
        check_acl("Graphics", "alice", [display, user])
        check_acl("Control", "alice", [user])
        for role, rows in [
            ("Control", [user, display]),
            ("Graphics", [user]),
            ("Graphics", [user, user]),
            ("Control", []),
            ("Control", [" 0: user:alice allow read,write,execute"]),
            ("Graphics", [user, display, " 2: group:staff allow write"]),
        ]:
            with self.assertRaises(ValueError):
                check_acl(role, "alice", rows)

    def test_socket_type_and_ownership(self):
        s = Mock()
        for uid, mode in [
            (1, stat.S_IFSOCK | 0o600),
            (0, stat.S_IFLNK | 0o600),
            (0, stat.S_IFSOCK | 0o606),
            (0, stat.S_IFSOCK | 0o660),
        ]:
            s.lstat.return_value = SimpleNamespace(st_uid=uid, st_mode=mode)
            with self.assertRaises(ValueError):
                owned(s, CONTROL, stat.S_ISSOCK, 0o077)

    def test_provider_is_unprivileged_and_launched_by_system(self):
        g = Mock()
        state = {"launchd": {"owner": 501, "process": {"pid": 45}}}
        for row in [
            f"45 1 0 {EXE}",
            f"45 40 501 {EXE}",
            f"44 1 501 {EXE}",
            "45 1 501 /tmp/gpu-provider",
        ]:
            g.read.return_value = row
            with self.assertRaises(ValueError):
                verify_process(g, state)
        g.read.return_value = f"45 1 501 {EXE}"
        verify_process(g, state)
        self.assertEqual(state["launchd"]["verified"]["uid"], 501)


if __name__ == "__main__":
    unittest.main()
