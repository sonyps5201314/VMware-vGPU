"""核对 RGFX07 回传解析器对损坏的响应和跨路径差异的处理。"""

import hashlib
import struct
import unittest

import metal_batch
import metal_resident
from metal_readback import (
    DRAW_FRAMES,
    DRAW_START,
    DRAW_UPLOAD,
    FRAME,
    PROFILE_BYTES,
    RESOURCE_CHECKED,
    RESOURCE_UPLOAD,
    TEXTURE_FRAMES,
    clears,
    compare,
    device_profile,
    paint,
    rect,
    resource_image,
    verify_reply,
    verify_resources,
)
from vm_screen import WindowCheck, expected_rgb, expected_tiles
from vmnet_metal import (
    captures,
    check_close,
    compare_session,
    provider_finished,
    select_peer,
    unpack_capture,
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
    def test_partial_provider_log_is_not_completion(self):
        prefix = b"METAL_PROVIDER entry=1\nMETAL_LIMITS_OK\nMETAL_POOLED entry=2 parent=1\n"
        work = b"METAL_WORK_DONE\n"
        close = b"METAL_EXIT_CLOSE commands=1327\n"
        for partial in (
            b"",
            prefix,
            prefix + work,
            prefix + close,
            prefix + work + close[:-1],
            b"METAL_ABANDON completed=64 seed=",
        ):
            self.assertFalse(provider_finished(partial))
        self.assertTrue(provider_finished(prefix + work + close))
        self.assertTrue(provider_finished(prefix + b"METAL_AUTOCLOSE commands=1327\n" + work))
        self.assertTrue(provider_finished(prefix + b"METAL_ABANDON completed=64 seed=70\n"))

    def test_provider_stream_is_exactly_partitioned(self):
        def part(value):
            return struct.pack("<Q", len(value)) + value

        first = part(b"RGFX07\na") + part(b"abc")
        second = part(b"RGFX07\nb") + part(b"xy")
        self.assertEqual(
            list(captures(first + second, 2)), [[b"RGFX07\na", b"abc"], [b"RGFX07\nb", b"xy"]]
        )
        for data in (
            first,
            first + second[:-1],
            first + second + b"!",
            first + second + first,
            first + struct.pack("<Q", 32 * 1024 * 1024 + 1),
            first + part(b"RGFX06\n") + part(b"x"),
        ):
            with self.assertRaises(ValueError):
                list(captures(data, 2))

    def test_provider_preserves_all_fields_except_the_checked_pipeline_id(self):
        def session_data(identifier, flags=0):
            frame = bytearray(FRAME)
            self.assertTrue(paint(frame, 19, 0))
            pipeline = struct.pack(
                "<IIQQQQQQIIIIII",
                0x402,
                80,
                22,
                (2 << 40) + 3,
                0,
                identifier,
                0,
                0,
                0,
                4,
                0,
                0,
                0,
                flags,
            )
            completion = struct.pack("<IIQQQQII", 1024, 48, 3, (2 << 40) + 4, 10, 20, 0, 0)
            raw = reply(1)
            data = (
                raw[:-19]
                + b"\x01" * 3
                + pipeline
                + b"\x03"
                + completion
                + frame
                + b"\x02" * 3
                + raw[-19:]
            )
            return verify_reply(data, 19, 1, textures=1) | {
                "seed": 19,
                "guest_to_host": 123,
                "guest_to_host_sha256": "abc",
                "host_to_guest": len(data),
            }

        first, second = session_data(1), session_data(2)
        compare_session(first, first, 1)
        compare_session(first, second, 2)
        with self.assertRaises(ValueError):
            compare(first, second)
        for bad in (
            first,
            session_data(3),
            session_data(2, 1),
            second | {"readback_sha256": "wrong"},
            second | {"events_without_times_sha256": first["events_without_times_sha256"]},
        ):
            with self.assertRaises(ValueError):
                compare_session(first, bad, 2)

    def test_iogpu_work_and_shutdown_are_both_required(self):
        done = b"METAL_WORK_DONE"
        close = b"METAL_EXIT_CLOSE commands=1327"
        auto = b"METAL_AUTOCLOSE commands=1327"
        ack = b"RGFXPASS\n"
        check_close([done, close], ack, True)
        check_close([auto, done], ack, True)
        for lines, payload in (
            ([done], ack),
            ([done, close], b""),
            ([auto, done, close], ack),
            ([done, done, close], ack),
            ([close, done], ack),
            ([b"RGFXPASS"], ack),
        ):
            with self.assertRaises(ValueError):
                check_close(lines, payload, True)
        with self.assertRaises(ValueError):
            check_close([done, close], ack, False)

    def test_resident_images_and_partial_updates(self):
        self.assertEqual((metal_resident.READBACK, metal_resident.UPLOAD), (1572864, 721920))
        result = hashlib.sha256()
        for frame in range(32):
            for slot in range(4):
                data = metal_resident.image(103, frame, slot)
                self.assertEqual(len(data), 64 * 48 * 4)
                result.update(data)
        self.assertEqual(
            result.hexdigest(), "ab916958e8ba4595cb54b67f87b6b841c2ec078758d2702680f6de6ce16dbf79"
        )
        tiles = expected_tiles(103, 0, 256, 192)

        def sample(x, y):
            pos = 3 * (256 * y + x)
            return tuple(tiles[pos : pos + 3])

        self.assertEqual(sample(0, 0), (201, 103, 103))
        self.assertEqual(sample(21, 15), (201, 96, 133))
        self.assertEqual(sample(22, 15), (79, 96, 136))
        self.assertEqual(sample(128, 0), (146, 31, 109))
        self.assertEqual(sample(0, 96), (189, 47, 229))
        self.assertEqual(sample(128, 96), (232, 47, 229))
        with self.assertRaises(ValueError):
            expected_tiles(103, 0, 128, 128)

    def test_texture_batches_split_on_reused_image(self):
        def pack(op, body):
            return struct.pack("<II", op, len(body)) + body

        def clear(texture):
            body = bytearray(344)
            struct.pack_into("<II", body, 0, 0x300, 344)
            struct.pack_into("<H", body, 40, 1)
            struct.pack_into("<Q", body, 200, texture)
            return pack(5, body)

        def read(texture):
            body = bytearray(200)
            struct.pack_into("<II", body, 0, 0x300, 200)
            struct.pack_into("<H", body, 64, 0x3003)
            struct.pack_into("<Q", body, 72, texture)
            return pack(5, body) + pack(4, struct.pack("<QII", 1, 0, 12288))

        def inspect(body):
            return metal_batch.inspect_requests(b"RGFX07\n" + pack(8, body))

        info = inspect(clear(11) + read(12))
        self.assertEqual(info["images"], {"textures": 2, "renders": 1, "writes_only": 1})
        self.assertEqual(info["readback"], 12288)
        self.assertEqual(info["requests_saved"], 2)
        for bad in (
            clear(11) + read(11),
            clear(11) + clear(11),
            clear(11) + read(12)[:-24],
            clear(11) + clear(12) + pack(4, bytes(16)),
        ):
            with self.assertRaises(ValueError):
                inspect(bad)

    def test_batch_removes_only_outer_header(self):
        def record(op, data):
            return struct.pack("<II", op, len(data)) + data

        fill = record(5, struct.pack("<II", 0x300, 128) + bytes(120))
        read = record(4, struct.pack("<QII", 91, 4, 16))
        copy = record(5, struct.pack("<II", 0x300, 136) + bytes(128))
        write = record(3, struct.pack("<QI", 90, 40) + bytes(range(16)))
        group = fill + read + write + copy + read
        head = b"RGFX07\n"
        serial = metal_batch.inspect_requests(head + group)
        grouped = metal_batch.inspect_requests(head + record(8, group))
        self.assertEqual(grouped["expanded_sha256"], serial["expanded_sha256"])
        self.assertEqual(grouped["expanded_bytes"], serial["expanded_bytes"])
        self.assertEqual(grouped["requests_saved"], 4)
        self.assertEqual(grouped["widths"], {"2": 1})
        self.assertEqual(grouped["upload"], 16)
        self.assertEqual(grouped["readback"], 32)
        for bad in (
            read + fill,
            fill + read,
            group[:-1],
            group + write,
            group + record(8, group),
            group * 5,
            group + copy + read,
            group + write + fill + read,
        ):
            with self.assertRaises(ValueError):
                metal_batch.inspect_requests(head + record(8, bad))

    def test_async_completion_order_and_corruption(self):
        seq = []
        raw = bytearray()
        for batch, lane, copy, size in metal_batch.layout():
            value = 103 + 7 * batch + 29 * lane
            if copy:
                raw += b"\x03"
                raw.extend((value + 13 * i + i // 257) & 255 for i in range(size))
            else:
                raw += bytes([value & 255]) * size

        def verify():
            pos = 0

            def take(n):
                nonlocal pos
                pos += n
                return raw[pos - n : pos]

            return metal_batch.verify_bursts(take, seq.append, 559, 103, hashlib.sha256())

        self.assertEqual(
            verify(), "862278805887bcaaf90c9fda550c4519089ded329294a37b8695ebaa9b75221f"
        )
        self.assertEqual(seq, list(range(560, 944)))
        for i in (12, 1024, 1025, -1):
            raw[i] ^= 1
            with self.assertRaises(ValueError):
                verify()
            raw[i] ^= 1

    def test_resource_reuse_and_corrupted_replies(self):
        self.assertEqual((RESOURCE_CHECKED, RESOURCE_UPLOAD), (225280, 86016))
        copied = bytes((157 + 13 * i) & 255 for i in range(4096))
        raw = bytearray(b"\x01" * 6 + b"\xd0" * 8192 + b"\x02\x01\x03" + copied + b"\x03" + copied)
        raw += b"\x02" * 6 + b"\x01" * 6
        for i in (0, 1, 2, 3):
            raw += b"\x03" + resource_image(103, i)
        for i in (3, 2, 1, 0):
            raw += resource_image(103, i)
        raw += b"\x02\x01\x03" + resource_image(103, 4)
        for i in (3, 0, 2):
            raw += resource_image(103, i)
        raw += b"\x02" * 6

        def parse(data):
            pos = 0
            seq = []

            def take(n):
                nonlocal pos
                pos += n
                return data[pos - n : pos]

            digest = verify_resources(take, seq.append, 544, 103, hashlib.sha256())
            self.assertEqual(seq, list(range(545, 560)))
            self.assertEqual(pos, len(raw))
            return digest

        self.assertEqual(
            parse(raw), "55239d2b500ae9810830fff9d16bdd0a18bb9b8be3943c67979dd8ccbccd522a"
        )
        for i in (0, 8198, 15000, 16395, 100000, -7, -1):
            broken = raw.copy()
            broken[i] ^= 1
            with self.subTest(offset=i), self.assertRaises(ValueError):
                parse(broken)

    def test_vmnet_endpoint_pinned_to_host_and_lease(self):
        cfg = {"host_ip": "192.168.17.1", "peer": "192.168.17.77"}
        line = b"VMNET_READY address=192.168.17.77 port=56001 host=192.168.17.1"
        self.assertEqual(select_peer(line, cfg), "192.168.17.77:56001")
        for wrong in (
            line.replace(b".77", b".78"),
            line.replace(b"host=192", b"host=193"),
            line.replace(b"56001", b"0"),
            line.replace(b"56001", b"65536"),
            line + b" unexpected",
        ):
            with self.assertRaises(ValueError):
                select_peer(wrong, cfg)

    def test_vmnet_record_preserves_boundaries(self):
        request = b"RGFX07\n" + struct.pack("<II", 7, 0)
        answer = b"\x10RGFXPASS\n"
        record = b"".join(struct.pack("<Q", len(b)) + b for b in (request, answer))
        self.assertEqual(unpack_capture(record), [request, answer])
        for wrong in (
            record[:-1],
            record + b"!",
            record[:8],
            record.replace(b"07", b"05"),
            struct.pack("<Q", 1 << 32) + record[8:],
        ):
            with self.assertRaises(ValueError):
                unpack_capture(wrong)

    def test_device_profile_requires_matching_version_and_identity(self):
        raw = bytearray(PROFILE_BYTES)
        struct.pack_into("<IIQ", raw, 0, 0x58464752, 3, 4)
        info = memoryview(raw)[16:]
        struct.pack_into("<6I5Q", info, 0, 3, 3, 0, 1, 0, 0, 91, 0, 32, 16, 8)
        struct.pack_into("<Q", info, 368, 1 << 30)
        struct.pack_into("<q", info, 464, 2002)
        info[976] = info[1040] = 1
        info[1112:1115] = b"GPU"
        data = reply(12)
        rebuilt = data[:1] + raw + data[1:]
        profile = verify_reply(rebuilt, 19, 1, with_device=True)["profile"]
        self.assertEqual(profile["name"], "GPU")
        self.assertEqual(profile["device"]["id"], 91)
        self.assertEqual(profile["device"]["mac2"], 1)
        for pos in (0, 4, 16, 16 + 1112):
            bad = raw.copy()
            bad[pos] = 0
            with self.assertRaises(ValueError):
                device_profile(bad)
        for pos in (4, 8, 12, 16, 20):
            bad = raw.copy()
            struct.pack_into("<I", bad, 16 + pos, 0xFFFFFFFF)
            with self.assertRaises(ValueError):
                device_profile(bad)
        with self.assertRaises(ValueError):
            verify_reply(data, 19, 1, with_device=True)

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
        for i in range(DRAW_START):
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
        raw = reply(15)[:-19] + b"\x01" * 3
        offset = len(raw)
        raw += struct.pack(
            "<IIQQQQQQIIIIII",
            0x402,
            80,
            22,
            (2 << 40) + 3,
            0,
            1,
            0,
            0,
            0,
            4,
            0,
            0,
            0,
            0,
        )
        texture = hashlib.sha256()
        image = bytearray(FRAME)
        for i in range(6):
            if paint(image, 19, i):
                raw += b"\x03"
            raw += struct.pack("<IIQQQQII", 1024, 48, i + 3, (2 << 40) + i + 4, 100, 115, 0, 0)
            raw += image
            texture.update(image)
        raw += b"\x02" * 13 + b"RGFXPASS\n"
        got = verify_reply(raw, 19, 1, 6)
        self.assertEqual(got["texture_sha256"], texture.hexdigest())
        self.assertEqual(got["gpu_ns"], 120)
        for pos in (
            offset,
            offset + 4,
            offset + 16,
            offset + 68,
            offset + 72,
            -22,
            -23,
            -23 - FRAME,
            -23 - FRAME - 1,
        ):
            bad = raw.copy()
            bad[pos] ^= 1
            with self.assertRaises(ValueError):
                verify_reply(bad, 19, 1, 6)
        with self.assertRaises(ValueError):
            verify_reply(raw, 19, 1, 5)

    def test_draw_corners_and_scissor_edges(self):
        image = bytearray(FRAME)
        hashes = set()
        for i in range(DRAW_START, TEXTURE_FRAMES):
            self.assertTrue(clears(i))
            self.assertEqual(rect(i), (0, 0, 0, 0))
            self.assertEqual(paint(image, 103, i), DRAW_UPLOAD)
            hashes.add(hashlib.sha256(image).digest())
        self.assertEqual(len(hashes), DRAW_FRAMES)
        paint(image, 103, DRAW_START)

        # 103 循环左移三位是 59。分界线在第 46 列与第 83 行。
        def pixel(x, y):
            p = (128 * y + x) * 4
            return tuple(image[p : p + 4])

        self.assertEqual(pixel(45, 82), (229, 47, 103, 255))
        self.assertEqual(pixel(46, 82), (33, 103, 196, 255))
        self.assertEqual(pixel(45, 83), (103, 199, 55, 255))
        self.assertEqual(pixel(46, 83), (111, 32, 152, 255))

    def test_scanout_content_and_sequence(self):
        rgb = expected_rgb(103, DRAW_START, 256)
        self.assertEqual(len(rgb), 256 * 256 * 3)
        self.assertEqual(
            hashlib.sha256(rgb).hexdigest(),
            "a93aa01c70c6d33bc25d3bde78dcd283b421d879aab4bf9721dbaadc2a904ae1",
        )
        trial = WindowCheck(lambda: self.fail("错误帧不应触发采样"), 103)
        for line in [
            b"METAL_PRESENT frame=117 x=0 y=0 size=256 surface=1",
            b"METAL_PRESENT frame=96 x=0 y=0 size=255 surface=1",
            b"METAL_PRESENT frame=96 x=0 y=0 size=256 surface=0",
        ]:
            with self.subTest(line=line), self.assertRaises(ValueError):
                trial.observe(line)
        with self.assertRaises(ValueError):
            trial.result()


if __name__ == "__main__":
    unittest.main()
