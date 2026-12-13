"""独立解析 RGFX07 的回传，按输入种子重建每一轮的完整及局部 GPU 结果。"""

import hashlib
import struct

import metal_resident
from metal_batch import COUNT, verify_bursts
from prepare_tahoe import check

ROUNDS = 192
FRAME = 65536
PROFILE_BYTES = 16 + 1432 + 64 * 160
DRAW_START = 96
DRAW_FRAMES = 64
DRAW_UPLOAD = 4 * 256 + 16
TEXTURE_FRAMES = DRAW_START + DRAW_FRAMES


def clears(index):
    return index >= DRAW_START or (index >= 80 and index % 2 == 0)


def rect(index):
    if clears(index):
        return (0, 0, 0, 0)
    if index < 80 and index % 29 == 0:
        return (0, 0, 128, 128)
    if index < 80 and index % 5 == 0:
        return (0, 0, 0, 0)
    fixed = {1: (127, 127, 1, 1), 2: (0, 17, 128, 1), 3: (22, 0, 1, 128)}
    if index in fixed:
        return fixed[index]
    w, h = 1 + index * 5 % 63, 1 + index * 11 % 37
    return index * 31 % (129 - w), index * 53 % (129 - h), w, h


def paint(image, seed, index):
    if index >= DRAW_START:
        v = (seed + (index - DRAW_START) * 37) % 256
        x = 24 + v % 81
        y = 24 + ((v * 8) % 256 + v // 32) % 81
        top = bytes((229, 47, v, 255)) * x + bytes((33, v, 196, 255)) * (128 - x)
        bottom = bytes((v, 199, 55, 255)) * x + bytes((111, 32, 255 - v, 255)) * (128 - x)
        image[:] = top * y + bottom * (128 - y)
        return DRAW_UPLOAD
    if clears(index):
        image[:] = bytes(
            (seed ^ index, (3 * seed + 5 * index) % 256, (seed + 17 * index) % 256, 255)
        ) * (128 * 128)
        return 0
    x, y, w, h = rect(index)
    for row in range(y, y + h):
        for col in range(x, x + w):
            at = 4 * (row * 128 + col)
            image[at : at + 4] = bytes(
                (
                    (seed + col * 3 + index * 17) % 256,
                    (row * 5 + index * 31) % 256,
                    ((col ^ row ^ seed) + index * 7) % 256,
                    255 - (row + col + index) % 64,
                )
            )
    return ((w * 4 + 255) // 256) * 256 * h


def device_profile(raw):
    check(len(raw) == PROFILE_BYTES, "设备能力数据长度不同")
    magic, wire, features = struct.unpack_from("<IIQ", raw)
    check(magic == 0x58464752 and wire == 3 and features & 4, "设备标识、协议或提交特性不符")
    info = raw[16:]
    version, n, arch, families, sets, formats = struct.unpack_from("<6I", info)
    check(
        version == 3
        and 0 < n <= 256
        and arch <= 64
        and families <= 32
        and sets <= 32
        and formats <= 160,
        "设备信息版本、名称或能力计数无效",
    )
    name = info[1112 : 1112 + n].decode("utf8")
    check(name.isprintable(), "设备名包含不可显示字符")
    registry, _, x, y, z = struct.unpack_from("<5Q", info, 24)
    values = struct.unpack_from(f"<{families}q", info, 464)
    answers = dict(zip(values, info[976 : 976 + families], strict=True))
    maximum = struct.unpack_from("<Q", info, 312 + 7 * 8)[0]
    check(
        registry and x and y and z and info[1040] == 1 and maximum >= FRAME, "设备缺少绘制所需能力"
    )
    return {
        "name": name,
        "architecture": info[1368 : 1368 + arch].decode("utf8"),
        "host_max_buffer": maximum,
        "caps": {
            "version": wire,
            "info": version,
            "name_bytes": n,
            "formats": formats,
            "families": families,
            "features": features,
        },
        "device": {
            "id": registry,
            "threads_x": x,
            "threads_y": y,
            "threads_z": z,
            "max_buffer": FRAME,
            "unified": info[1084],
            "mac2": answers.get(2002, 0),
            "sample1": info[1040],
        },
        "sha256": hashlib.sha256(raw).hexdigest(),
    }


IMAGE_SIZES = ((64, 32), (128, 32), (64, 64), (128, 64), (64, 16))
IMAGE_ORDER = (0, 1, 2, 3, 3, 2, 1, 0, 4, 3, 0, 2)
RESOURCE_COMMANDS = (128, 136, 136) + tuple(312 if i < 4 or i == 8 else 200 for i in range(12))
RESOURCE_CHECKED = 16384 + sum(4 * IMAGE_SIZES[i][0] * IMAGE_SIZES[i][1] for i in IMAGE_ORDER)
RESOURCE_UPLOAD = 8192 + sum(4 * w * h for w, h in IMAGE_SIZES)


def resource_image(seed, pattern):
    w, h = IMAGE_SIZES[pattern]
    result = bytearray()
    for y in range(h):
        for x in range(w):
            result.extend(
                (
                    (seed + 53 * pattern + y * w + x) % 256,
                    pattern + y,
                    ((seed ^ pattern) + 4 * x) % 256,
                    255,
                )
            )
    return result


def verify_resources(take, completion, previous, seed, pixels):
    summary = hashlib.sha256()
    index = previous

    def command(prefix, expected):
        nonlocal index
        index += 1
        check(take(len(prefix)) == prefix, f"多资源命令 {index} 的创建、上传或释放回执不符")
        completion(index)
        data = take(len(expected))
        check(data == expected, f"多资源命令 {index} 内容不同")
        pixels.update(data)
        summary.update(data)

    command(b"\x01" * 6, bytes([seed ^ 0xB7]) * 8192)
    copied = bytes((seed + 54 + 13 * i) % 256 for i in range(256, 4352))
    command(b"\x02\x01\x03", copied)
    command(b"\x03", copied)
    images = [resource_image(seed, i) for i in range(5)]
    for i, pattern in enumerate(IMAGE_ORDER):
        prefix = b""
        if i == 0:
            prefix = b"\x02" * 6 + b"\x01" * 6
        if i == 8:
            prefix = b"\x02\x01"
        if i < 4 or i == 8:
            prefix += b"\x03"
        command(prefix, images[pattern])
    check(take(6) == b"\x02" * 6, "新分配的纹理或缓冲区未完全归还")
    return summary.hexdigest()


def verify_reply(
    data,
    seed,
    rounds=ROUNDS,
    textures=0,
    *,
    with_device=False,
    resources=False,
    bursts=False,
    resident=False,
    abandoned=False,
):
    pos = 0
    total = 0
    previous = 0
    pixels = hashlib.sha256()
    events = hashlib.sha256()
    first_pipeline_events = hashlib.sha256()
    wire_identifier = None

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
        first_pipeline_events.update(raw[:24] + raw[40:])

    check(take(1) == bytes([seed]), "连接握手不符")
    profile = device_profile(take(PROFILE_BYTES)) if with_device else None
    check(take(10) == b"\x01" * 10, "对象创建回执不符")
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
    if abandoned:
        check(
            rounds == 32
            and with_device
            and not (textures or resources or bursts or resident)
            and pos == len(data)
            and total > 0,
            "提前结束的队列应恰好完成 32 轮填充和复制",
        )
        return {
            "completed": rounds * 2,
            "profile": profile,
            "gpu_ns": total,
            "readback_sha256": pixels.hexdigest(),
            "events_without_times_sha256": events.hexdigest(),
        }
    texture_bytes = hashlib.sha256()
    drawing = hashlib.sha256()
    pipeline = None
    if textures:
        check(take(3) == b"\x01" * 3, "纹理、库或管线创建未确认")
        reflection = take(80)
        info = struct.unpack("<IIQQQQQQIIIIII", reflection)
        tag, length, order, obj, resource, wire_identifier, threads = info[:7]
        check(
            (tag, length, info[11], info[12]) == (0x402, 80, 0, 0)
            and order > 0
            and obj >> 40 == 2
            and obj > previous,
            "渲染管线反射的类型、状态、序号或对象错误",
        )
        previous = obj
        events.update(reflection)
        # 同一宿主进程逐次分配管线标识。仅跨会话比较使用首条管线的标识，仍保存完整事件摘要。
        first_pipeline_events.update(reflection[:32] + struct.pack("<Q", 1) + reflection[40:])
        pipeline = {
            "object": obj,
            "resource": resource,
            "threads": threads,
            "seq": order,
        }
        image = bytearray(FRAME)
        for i in range(textures):
            if paint(image, seed, i):
                check(take(1) == b"\x03", "纹理或着色器常量上传未确认")
            completion(2 * rounds + i + 1)
            frame = take(FRAME)
            check(frame == image, f"纹理第 {i + 1} 帧的 BGRA 或保留区域不匹配")
            pixels.update(frame)
            texture_bytes.update(frame)
            if i >= DRAW_START:
                drawing.update(frame)
        released = 1 if resident else 3
        check(take(released) == b"\x02" * released, "纹理、库或管线释放时机错误")
    extra = (
        verify_resources(take, completion, rounds * 2 + textures, seed, pixels)
        if resources
        else None
    )
    before_bursts = total
    async_hash = (
        verify_bursts(
            take,
            completion,
            rounds * 2 + textures + (len(RESOURCE_COMMANDS) if resources else 0),
            seed,
            pixels,
        )
        if bursts
        else None
    )
    before_images = total
    image_hash = None
    if resident:
        check(resources and bursts and textures > 0, "驻留图像验证缺少前序命令")
        image_hash = metal_resident.verify(
            take, completion, rounds * 2 + textures + len(RESOURCE_COMMANDS) + COUNT, seed, pixels
        )
    check(
        take(10) == b"\x02" * 10 and take(9) == b"RGFXPASS\n" and pos == len(data),
        "资源释放、结束回执或总长度错误",
    )
    return {
        "profile": profile,
        "resource_sha256": extra,
        "async_sha256": async_hash,
        "async_gpu_ns": before_images - before_bursts,
        "resident_sha256": image_hash,
        "resident_gpu_ns": total - before_images,
        "pipeline": pipeline,
        "pipeline_wire_identifier": wire_identifier,
        "first_pipeline_events_sha256": first_pipeline_events.hexdigest(),
        "draw_sha256": drawing.hexdigest() if textures > DRAW_START else None,
        "texture_sha256": texture_bytes.hexdigest() if textures else None,
        "readback_sha256": pixels.hexdigest(),
        "events_without_times_sha256": events.hexdigest(),
        "gpu_ns": total,
    }


def compare(reference, candidate):
    if "batch" in reference or "batch" in candidate:
        for item in (reference, candidate):
            b = item.get("batch")
            check(
                b and item["guest_to_host"] == b["expanded_bytes"] + 8 * b["groups"],
                "批次累计长度不同",
            )
            if b["groups"] == 0:
                check(b["expanded_sha256"] == item["guest_to_host_sha256"], "逐条请求摘要不符")
        for key in ("expanded_sha256", "expanded_bytes"):
            check(reference["batch"][key] == candidate["batch"][key], f"展开批次后 {key} 不一致")
    else:
        for key in ("guest_to_host", "guest_to_host_sha256"):
            check(reference[key] == candidate[key], f"请求数据的 {key} 不同")
    for field in (
        "seed",
        "async_sha256",
        "resident_sha256",
        "host_to_guest",
        "readback_sha256",
        "texture_sha256",
        "draw_sha256",
        "pipeline",
        "profile",
        "resource_sha256",
        "events_without_times_sha256",
    ):
        check(reference[field] == candidate[field], f"两条传输路径的 {field} 不一致")
