"""核对图层来源、回读、回调配对与释放记录不能互相替代。"""

import hashlib
import tempfile
import unittest
from pathlib import Path

from metal_readback import DRAW_START, FRAME, paint
from tahoe_drawable import FRAMES, verify_pixels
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

    def test_source_change_requires_one_original_site(self):
        template = b'#import "RgfxCommandObjects.h"\n\tRgfxCommandQueue *queue = _queue;\n\t[queue rgfxNotePresents];'
        self.assertEqual(drawable_source(template).count(b"if (jkPresent("), 1)
        for invalid in (b"", template + template, template.replace(b"rgfxNotePresents", b"other")):
            with self.assertRaises(ValueError):
                drawable_source(invalid)


if __name__ == "__main__":
    unittest.main()
