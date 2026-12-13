"""独立解析 RGFX07 的回传，按输入种子重建每一轮的完整及局部 GPU 结果。"""

import hashlib
import struct

from prepare_tahoe import check

ROUNDS = 192
FRAME = 65536


def verify_reply(data, seed, rounds=ROUNDS):
    pos = 0
    total = 0
    previous = 0
    pixels = hashlib.sha256()
    events = hashlib.sha256()

    def take(n):
        nonlocal pos
        check(pos + n <= len(data), "RGFX07 回传截断")
        block = data[pos : pos + n]
        pos += n
        return block

    def completion(seq):
        nonlocal total, previous
        raw = take(48)
        tag, size, order, obj, start, end, status, error = struct.unpack("<IIQQQQII", raw)
        check(
            (tag, size, order, status, error) == (0x400, 48, seq, 0, 0),
            "完成消息的类型、长度、顺序或状态异常",
        )
        check(obj >> 40 == 2 and obj > previous and start <= end, "完成对象或 GPU 时间戳无效")
        previous = obj
        total += end - start
        events.update(raw[:24] + raw[40:])

    check(take(1) == bytes([seed]) and take(10) == b"\x01" * 10, "连接握手或对象创建回执不符")
    source = bytearray(((j * 37 + j // 257) ^ seed) & 255 for j in range(FRAME))
    for i in range(rounds):
        value = (seed + i) & 255
        at = (i * 157 % 4096) * 4
        n = 1024 + i * 4
        source[at + 9] ^= value
        completion(2 * i + 1)
        fill = take(FRAME)
        check(fill == bytes([value]) * FRAME, f"第 {i + 1} 轮填充数据不符")
        check(take(1) == b"\x03", "缺少上传确认")
        completion(2 * i + 2)
        copy = take(n)
        check(copy == source[at : at + n], f"第 {i + 1} 轮局部复制数据不符")
        pixels.update(fill)
        pixels.update(copy)
    check(
        take(10) == b"\x02" * 10 and take(9) == b"RGFXPASS\n" and pos == len(data),
        "资源释放、结束回执或总长度错误",
    )
    return {
        "readback_sha256": pixels.hexdigest(),
        "events_without_times_sha256": events.hexdigest(),
        "gpu_ns": total,
    }


def compare(reference, candidate):
    for field in (
        "seed",
        "guest_to_host",
        "guest_to_host_sha256",
        "host_to_guest",
        "readback_sha256",
        "events_without_times_sha256",
    ):
        check(reference[field] == candidate[field], f"两条传输路径的 {field} 不一致")
