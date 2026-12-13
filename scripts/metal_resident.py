"""根据种子、纹理号和帧号重建留在 GPU 中的内容，独立验证部分覆盖后的结果。"""

import hashlib

from prepare_tahoe import check

WIDTH, HEIGHT = 64, 48
ROUNDS, SLOTS = 32, 4
BYTES = WIDTH * HEIGHT * 4
WRITE_COUNT = ROUNDS * 2 * SLOTS
READ_COUNT = ROUNDS * SLOTS
UPLOAD = ROUNDS * (BYTES + 2 * 1040 + 4 * 8 * 256)
READBACK = READ_COUNT * BYTES
RENDERS = ROUNDS * 3
DRAWS = ROUNDS * 2 * 4


def commands():
    for frame in range(ROUNDS):
        for slot in range(SLOTS):
            yield (200, 344, 808, 808)[(frame + slot) % 4]
        yield from [200] * (SLOTS * 2)


def image(seed, frame, slot):
    value = (seed + frame * 19 + slot * 43) % 256
    mode = (frame + slot) % 4
    x0 = (frame * 7 + slot * 11) % 54
    y0 = (frame * 13 + slot * 3) % 41
    split_x = 8 + value % 48
    split_y = 8 + ((value * 8) % 256 + value // 32) % 32
    colors = ((229, 47, value), (33, value, 196), (value, 199, 55), (111, 32, 255 - value))
    data = bytearray()
    for y in range(HEIGHT):
        for x in range(WIDTH):
            if x0 <= x < x0 + 11 and y0 <= y < y0 + 8:
                color = ((value + 3 * (x - x0)) % 256, value ^ (y - y0), 201)
            elif mode == 0:
                color = ((value + 3 * x) % 256, value ^ y, 79)
            elif mode == 1:
                color = (255 - value, 31, value)
            else:
                color = colors[(x >= split_x) + 2 * (y >= split_y)]
            data.extend((*color, 255))
    return data


def verify(take, completion, previous, seed, pixels):
    check(take(SLOTS) == b"\x01" * SLOTS, "未确认四张驻留纹理")
    digest = hashlib.sha256()
    seq = previous
    for frame in range(ROUNDS):
        for lane in range(3 * SLOTS):
            slot = lane % SLOTS
            seq += 1
            if lane < 2 * SLOTS and (lane >= SLOTS or (frame + slot) % 4 != 1):
                check(take(1) == b"\x03", f"驻留纹理第 {seq} 条命令缺少上传确认")
            completion(seq)
            if lane >= 2 * SLOTS:
                raw = take(BYTES)
                check(raw == image(seed, frame, slot), f"驻留图像第 {frame} 轮纹理 {slot} 回读不符")
                digest.update(raw)
                pixels.update(raw)
    check(take(SLOTS + 2) == b"\x02" * (SLOTS + 2), "驻留纹理和绘制对象未全部释放")
    return digest.hexdigest()
