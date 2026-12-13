"""核对 RGFX07 回传解析器对损坏的响应和跨路径差异的处理。"""

import hashlib
import struct
import unittest

from metal_readback import (
    FRAME,
    TEXTURE_FRAMES,
    clears,
    compare,
    paint,
    rect,
    verify_reply,
)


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

    def test_texture_regions_and_clear_retention(self):
        image = bytearray(FRAME)
        sizes = []
        self.assertEqual(rect(1), (127, 127, 1, 1))
        self.assertEqual(rect(2), (0, 17, 128, 1))
        self.assertEqual(rect(3), (22, 0, 1, 128))
        for i in range(TEXTURE_FRAMES):
            old = image.copy()
            sz = paint(image, 103, i)
            sizes.append(sz)
            if clears(i):
                self.assertEqual(
                    image[:4], bytes([103 ^ i, (309 + i * 5) % 256, (103 + 17 * i) % 256, 255])
                )
                self.assertEqual(image, image[:4] * (FRAME // 4))
            elif not sz:
                self.assertEqual(image, old)
            elif i == 1:
                self.assertEqual(image[:-4], old[:-4])
                self.assertNotEqual(image[-4:], old[-4:])
            elif i == 81:
                self.assertEqual(image[:4], old[:4])
                self.assertNotEqual(image, old)
        self.assertEqual(sum(sizes), 528896)
        self.assertEqual(sizes.count(0), 23)

    def test_texture_reply_rejects_transposed_or_lost_bytes(self):
        raw = reply(15)[:-19] + b"\x01"
        texture = hashlib.sha256()
        image = bytearray(FRAME)
        for i in range(6):
            if paint(image, 19, i):
                raw += b"\x03"
            raw += struct.pack("<IIQQQQII", 1024, 48, i + 3, (2 << 40) + i + 4, 100, 115, 0, 0)
            raw += image
            texture.update(image)
        raw += b"\x02" * 11 + b"RGFXPASS\n"
        got = verify_reply(raw, 19, 1, 6)
        self.assertEqual(got["texture_sha256"], texture.hexdigest())
        self.assertEqual(got["gpu_ns"], 120)
        for pos in (-21, -20, -20 - FRAME, -20 - FRAME - 1):
            bad = raw.copy()
            bad[pos] ^= 1
            with self.assertRaises(ValueError):
                verify_reply(bad, 19, 1, 6)
        with self.assertRaises(ValueError):
            verify_reply(raw, 19, 1, 5)


if __name__ == "__main__":
    unittest.main()
