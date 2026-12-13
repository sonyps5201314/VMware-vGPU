"""核验目录驱动的去重、在途请求及校准计数。"""

import unittest
from copy import deepcopy

from tahoe_catalog import SYSTEM_MODES, validate_access

ENTRY = 4294968712
MODE = SYSTEM_MODES["serve-display"]
BASE = {
    "version": 1,
    "entry": ENTRY,
    "mode": MODE,
    "events": 3,
    "pending": 0,
    "pipe_attempts": 1,
    "dropped": 0,
    "rows": [
        {"pid": 203, "kind": 2, "key": 1, "result": 1, "first": 1, "count": 2},
        {"pid": 517, "kind": 1, "key": 4, "result": 0xE00002C7, "first": 3, "count": 1},
    ],
}


class CatalogAccess(unittest.TestCase):
    def test_in_flight(self):
        validate_access(BASE, ENTRY, MODE)
        validate_access(dict(BASE, pending=1, pipe_attempts=2), ENTRY, MODE)
        with self.assertRaises(ValueError):
            validate_access(dict(BASE, pending=1, pipe_attempts=3), ENTRY, MODE)

    def test_header(self):
        for key, value in [
            ("entry", ENTRY + 1),
            ("mode", 0),
            ("events", 2),
            ("dropped", -1),
            ("pending", True),
            ("version", 1.0),
            ("pipe_attempts", 0),
        ]:
            with self.subTest(key=key), self.assertRaises(ValueError):
                validate_access(dict(BASE, **{key: value}), ENTRY, MODE)

    def test_rows(self):
        for idx, key, value in [
            (0, "first", 2),
            (1, "first", 1),
            (1, "result", -1),
            (0, "key", 7),
            (0, "result", 2),
            (1, "count", 0),
            (0, "pid", False),
            (1, "kind", 3),
        ]:
            copy = deepcopy(BASE)
            copy["rows"][idx][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                validate_access(copy, ENTRY, MODE)

    def test_duplicate(self):
        copy = deepcopy(BASE)
        copy["rows"].append(dict(copy["rows"][0], first=4, count=1))
        copy["events"] += 1
        with self.assertRaises(ValueError):
            validate_access(copy, ENTRY, MODE)


if __name__ == "__main__":
    unittest.main()
