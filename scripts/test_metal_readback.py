"""核对 RGFX07 回传解析器对损坏的响应和跨路径差异的处理。"""

import struct
import unittest

from metal_readback import compare, verify_reply


def reply(ticks):
    def event(seq):
        return struct.pack("<IIQQQQII", 1024, 48, seq, (2 << 40) + seq, 100, 100 + ticks, 0, 0)

    raw = bytearray([19] + [1] * 10)
    raw += event(1) + bytes([19]) * 65536 + b"\x03" + event(2)
    data = bytearray((37 * i + i // 257) % 256 ^ 19 for i in range(1024))
    data[9] ^= 19
    raw += data + b"\x02" * 10 + b"RGFXPASS\n"
    return raw


class ReadbackTests(unittest.TestCase):
    def test_comparison_excludes_only_timestamps(self):
        plain = verify_reply(reply(38), 19, 1)
        other = verify_reply(reply(892), 19, 1)
        self.assertEqual(plain["gpu_ns"], 76)
        self.assertEqual(other["gpu_ns"], 1784)
        fields = {
            "seed": 19,
            "guest_to_host": 400,
            "guest_to_host_sha256": "abc",
            "host_to_guest": 70000,
        }
        before = fields | plain
        after = fields | other
        compare(before, after)
        for key in fields.keys() | {"readback_sha256", "events_without_times_sha256"}:
            with self.subTest(key=key), self.assertRaises(ValueError):
                compare(before, after | {key: None})

    def test_malformed(self):
        raw = reply(8)
        for i in (0, 1, 11, 15, 19, 32, 43, 51, 59, 59 + 65535, 59 + 65536, -20, -19, -1):
            bad = raw.copy()
            bad[i] ^= 127
            with self.subTest(position=i), self.assertRaises(ValueError):
                verify_reply(bad, 19, 1)
        for bad in (raw[:-1], raw + b"!", raw[:47]):
            with self.assertRaises(ValueError):
                verify_reply(bad, 19, 1)


if __name__ == "__main__":
    unittest.main()
