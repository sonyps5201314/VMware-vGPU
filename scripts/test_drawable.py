"""核对图层来源、回读、回调配对与释放记录不能互相替代。"""

import hashlib
import tempfile
import unittest
from pathlib import Path

from metal_readback import DRAW_START, FRAME, paint
from tahoe_catalog import display_link
from tahoe_drawable import (
    CHUNK,
    FRAMES,
    PAIRS,
    comparison,
    layout,
    transfers,
    verify_pixels,
)
from tahoe_metal import drawable_source


def sample(seed):
    events = ["LAYER_BOUND same=1 width=128 height=128 framebuffer_only=1"]
    for sid in (31, 52):
        events.append(
            f"LAYER_SURFACE id={sid} width=128 height=128 format=80 stride=512 plane=0 "
            "tex_usage=4 fourcc=1111970369 bpe=4 planes=0"
        )
    for i in range(FRAMES):
        data = bytearray(FRAME)
        paint(data, seed, DRAW_START + i)
        events.append(
            f"LAYER_DRAWABLE index={i} class=CAMetalDrawable texture=JKSurfaceTexture id={i + 7}"
        )
        events.append(
            f"LAYER_COPY surface={52 if i % 2 else 31} bytes={FRAME} sha256={hashlib.sha256(data).hexdigest()}"
        )
        events.append(f"LAYER_SHOWN index={i} id={i + 7} time={i + 17}.1")
    events.extend(("LAYER_RELEASE surface=31", "LAYER_RELEASE surface=52"))
    return events


class LayerTests(unittest.TestCase):
    def test_main_display_requires_actual_accelerator_lookup(self):
        path = "IOService:/test/JKVgpuPublished"
        fb = {
            "class": "VMwareFramebuffer",
            "id": 8,
            "IOAccelTypes": path,
            "IOAccelIndex": 0,
            "lookup": {"status": 0, "accelerator": 27, "index": 0},
        }
        dev = {"class": "JKVgpuPublished", "id": 27, "path": path, "IOAccelIndex": 0}
        main = {"id": 7, "main": 1, "framebuffer": 8, "gpu": {}}
        sample = {
            "display_status": 0,
            "displays": [main],
            "accelerators": [dev],
            "framebuffers": [fb],
        }
        self.assertEqual(display_link(sample, 27)["accelerator"], 27)
        for key, rows in [
            ("displays", [main, main]),
            ("displays", [main | {"framebuffer": 9}]),
            ("accelerators", [dev | {"id": 28}]),
            ("framebuffers", [fb | {"IOAccelTypes": "stale"}]),
            ("framebuffers", [fb | {"lookup": fb["lookup"] | {"accelerator": 26}}]),
            ("framebuffers", [fb | {"lookup": fb["lookup"] | {"status": 1}}]),
        ]:
            with self.assertRaises(ValueError):
                display_link(sample | {key: rows}, 27)

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.log = Path(folder.name) / "client.log"

    def validate(self, events):
        self.log.write_bytes(("\n".join(events) + "\n").encode())
        return verify_pixels(self.log, 36, True)

    def test_missing_frame_notification_or_wrong_surface(self):
        items = sample(36)
        self.assertEqual(len(self.validate(items)["frames"]), 6)
        for index in range(len(items)):
            with self.subTest(index=index), self.assertRaises(ValueError):
                self.validate(items[:index] + items[index + 1 :])
        for i, j in ((7, 4), (8, 5), (2, 1), (-1, -2)):
            bad = items.copy()
            bad[i] = bad[j]
            with self.assertRaises(ValueError):
                self.validate(bad)
        with self.assertRaises(ValueError):
            self.validate(sample(53))
        with self.assertRaises(ValueError):
            self.validate(items + ["METAL_PRESENT frame=96"])

    def test_wide_layout(self):
        for size, pitch, n, count, last in [
            ((959, 539), 3840, 2069760, 4, 496896),
            ((1920, 1080), 7680, 8294400, 16, 430080),
            ((4096, 1024), 16384, 16777216, 32, CHUNK),
        ]:
            self.assertEqual(
                layout(size),
                {
                    "pitch": pitch,
                    "padded": n,
                    "pixels": size[0] * size[1],
                    "blocks": count,
                    "last": last,
                },
            )
        for size in [(4097, 256), (0, 128), (4095, 1025), (128, 129)]:
            with self.assertRaises(ValueError):
                layout(size)

    def test_compare_order_bytes_and_timings(self):
        size = layout((1920, 1080))

        def line(i, op):
            return f"LAYER_TRANSFER index={i} op={op} requests={16 if op == 4 else 1} bytes=8294400 elapsed_us={1000 if i < 4 else 14 - op}".encode()

        lines = [line(i, (4, 9, 9, 4)[i % 4]) for i in range(2 * PAIRS)]

        def parse(items):
            return transfers(b"\n".join(items), size, 2 * PAIRS, True)

        rows = [{"sha256": i // 2, "transfer": t} for i, t in enumerate(parse(lines))]
        stats = comparison(rows)
        self.assertEqual(
            (
                stats["op4_median_us"],
                stats["op9_median_us"],
                stats["requests"],
                stats["op9_wins"],
            ),
            (10, 5, 238, 12),
        )
        rows[-1]["sha256"] = 1
        with self.assertRaises(ValueError):
            comparison(rows)
        for bad in [[], [lines[0], lines[0]], [line(0, 9)], [line(1, 4)]] + [
            [lines[0].replace(a, b)]
            for a, b in [
                (b"=16 ", b"=1 "),
                (b"=8294400", b"=8294399"),
                (b"=1000", b"=0"),
                (b"=1000", b"=-1"),
                (b"=1000", b"=9us"),
            ]
        ]:
            with self.assertRaises(ValueError):
                parse(bad + lines[1:])
        with self.assertRaises(ValueError):
            transfers(lines[0], size, 1, False)
        with self.assertRaises(ValueError):
            self.validate(sample(36) + [line(0, 9).decode()])

    def test_source_change_requires_one_original_site(self):
        template = b'#import "RgfxCommandObjects.h"\n\tRgfxCommandQueue *queue = _queue;\n\t[queue rgfxNotePresents];'
        limit = b"\n- (NSUInteger)maxCommandBufferCount\n{\n\treturn _maxCount;\n}"
        template += limit
        self.assertEqual(drawable_source(template).count(b"jkSetUnclaimedLimit:"), 1)
        self.assertEqual(drawable_source(template).count(b"if (jkPresent("), 1)
        for invalid in (
            b"",
            template + template,
            template.replace(b"rgfxNotePresents", b"other"),
            template.replace(limit, b""),
            template + limit,
        ):
            with self.assertRaises(ValueError):
                drawable_source(invalid)


if __name__ == "__main__":
    unittest.main()
