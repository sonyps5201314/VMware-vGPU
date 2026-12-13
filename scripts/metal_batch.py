"""独立核对异步 Metal 队列的批次边界、命令顺序和每条操作的回读。"""

import hashlib
import struct

from prepare_tahoe import check

BURSTS = 48
LANES = 8
COUNT = BURSTS * LANES


def layout():
    for batch in range(BURSTS):
        for lane in range(LANES):
            copy = (batch + lane) % 2
            size = 1024 + 4 * ((17 * batch + 31 * lane) % 769)
            yield batch, lane, copy, size


COMMANDS = [136 if copy else 128 for _, _, copy, _ in layout()]
UPLOAD = sum(size for _, _, copy, size in layout() if copy)
READBACK = sum(size for _, _, _, size in layout())


def verify_bursts(take, completion, previous, seed, pixels):
    digest = hashlib.sha256()
    for batch, lane, copy, size in layout():
        index = previous + 1 + batch * LANES + lane
        base = (seed + 7 * batch + 29 * lane) % 256
        if copy:
            check(take(1) == b"\x03", f"第 {index} 条异步拷贝未确认上传")
            expected = bytes((base + i * 13 + i // 257) % 256 for i in range(size))
        else:
            expected = bytes([base]) * size
        completion(index)
        data = take(size)
        check(data == expected, f"第 {index} 条异步命令回读不同")
        digest.update(data)
        pixels.update(data)
    return digest.hexdigest()


def records(data):
    offset = 0
    while offset < len(data):
        check(len(data) - offset >= 8, "请求记录头截断")
        op, length = struct.unpack_from("<II", data, offset)
        end = offset + 8 + length
        check(end <= len(data), "请求记录超出边界")
        yield op, data[offset + 8 : end], data[offset:end]
        offset = end


def inspect_requests(data):
    check(data[:7] == b"RGFX07\n", "Metal 连接标识不符")
    serial = bytearray(data[:7])
    sizes = []
    copies = uploaded = downloaded = 0
    textures = renders = writes_only = 0
    for tag, body, raw in records(memoryview(data)[7:]):
        if tag != 8:
            check(1 <= tag <= 7, "未知请求类型")
            serial.extend(raw)
            continue
        check(0 < len(body) <= 65536, "批次尺寸异常")
        # 对照路径每条都有相同的上传、提交、回读记录，只移除外部批次头。
        serial.extend(body)
        state = "start"
        count = 0
        texture_ids = set()
        for op, msg, _ in records(body):
            if state == "start" and op == 3:
                check(len(msg) > 12, "批次上传记录截断")
                copies += 1
                uploaded += len(msg) - 12
                state = "upload"
            elif state in ("start", "upload") and op == 5:
                n = len(msg)
                uploaded_before = state == "upload"
                check(n in (112, 120, 128, 136, 200, 312, 344, 504, 808, 968), "批次操作长度异常")
                check(struct.unpack_from("<II", msg) == (0x300, len(msg)), "批次命令头异常")
                has_upload = n in (120, 136, 312, 808, 968)
                read = n not in (344, 808)
                texture = None
                if n in (200, 312):
                    op_tag = struct.unpack_from("<H", msg, 64)[0]
                    check(op_tag in (0x3001, 0x3003), "纹理批次操作错误")
                    has_upload = op_tag == 0x3001
                    check(n == 200 or has_upload, "纹理组合命令缺少上传")
                    read = n == 312 or not has_upload
                    texture = struct.unpack_from("<Q", msg, 80 if has_upload else 72)[0]
                if n in (344, 504, 808, 968):
                    check(struct.unpack_from("<H", msg, 40)[0] == 1, "渲染通道标记错误")
                    texture = struct.unpack_from("<Q", msg, 200)[0]
                    renders += 1
                if texture is not None:
                    check(texture and texture not in texture_ids, "同一批次内重复访问纹理")
                    texture_ids.add(texture)
                    textures += 1
                check(has_upload == uploaded_before, "上传与命令类型不匹配")
                writes_only += int(not read)
                count += 1
                state = "submit" if read else "start"
            elif state == "submit" and op == 4:
                check(len(msg) == 16, "批次回读记录截断")
                downloaded += struct.unpack_from("<I", msg, 12)[0]
                state = "start"
            else:
                raise ValueError("批次操作次序错误")
        check(2 <= count <= LANES and state == "start", "批次条数或末条记录异常")
        sizes.append(count)
    check(len(data) == len(serial) + len(sizes) * 8, "批次头累计字节不符")
    return {
        "expanded_bytes": len(serial),
        "expanded_sha256": hashlib.sha256(serial).hexdigest(),
        "groups": len(sizes),
        "commands": sum(sizes),
        "peak": max(sizes, default=0),
        "widths": {str(size): sizes.count(size) for size in sorted(set(sizes))},
        "upload": uploaded,
        "readback": downloaded,
        "requests_saved": 2 * sum(sizes) + copies - writes_only - len(sizes),
        "images": {"textures": textures, "renders": renders, "writes_only": writes_only},
    }
