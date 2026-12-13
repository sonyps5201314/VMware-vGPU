"""独立复算图案和摘要，按 GPU 回读的原始像素生成无损预览。"""
import hashlib
import json
from pathlib import Path
import re
import struct
import sys
import zlib


def png(frames, side=128):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))
    pixels = bytearray()
    for y in range(side):
        pixels.append(0)
        for data in frames:
            for x in range(side):
                pos = 4*(side*y+x)
                b, g, r, a = data[pos:pos+4]
                pixels.extend((r, g, b, a))
    header = struct.pack(">IIBBBBB", side*len(frames), side, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))


def verify(folder):
    log = (folder / "host.log").read_text(encoding="utf-8", errors="replace")
    vmware = (folder / "vmware.log").read_text(encoding="utf-8", errors="replace")
    boot = [ln for ln in vmware.splitlines() if any(s in ln for s in
            ("Log for VMware Workstation pid=", "Monitor Mode:", "About to do EFI boot:", "VMX exit (0)."))]
    textured = "RGFX03 连接成功" in log
    if (len(boot) != 4 or "About to do EFI boot:" not in boot[2] or "VMX exit (0)." not in boot[3]
            or log.count("客体确认") != (7 if textured else 4) or "RGFXPASS" not in log.splitlines()):
        raise ValueError("缺少完整的虚拟机启动、客体确认或退出记录")
    seed, records = verify_pixels(folder, log, textured)
    evidence = dict(run=folder.name, seed=seed, frames=records, boot=boot,
                    host_sha256=hashlib.sha256((folder/"host.log").read_bytes()).hexdigest(),
                    vmware_sha256=hashlib.sha256((folder/"vmware.log").read_bytes()).hexdigest())
    (folder/"draw.json").write_text(json.dumps(evidence,indent=2)+"\n",encoding="utf-8",newline="\n")
    print(f"{len(records)} 帧共 {len(records)*65536} 字节验证通过，输出目录 {folder}")


def verify_pixels(folder, log, textured):
    match = re.search(r"^RGFX0[236] 连接成功，种子 (\d+)$", log, re.M)
    if not match:
        raise ValueError("缺少绘制协议和种子")
    seed = int(match[1])
    records, frames = [], []
    for seq in (2, 3, 4):
        data = (folder / f"frame-{seq}.bgra").read_bytes()
        value = (seed + seq*29) % 256
        x = 24 + value % 81
        y = 24 + ((8*value % 256) + value//32) % 81
        colors = [(229,47,value,255),(33,value,196,255),(value,199,55,255),(111,32,255-value,255)]
        top, bottom = [bytes(colors[i])*x + bytes(colors[i+1])*(128-x) for i in (0,2)]
        if data != top*y + bottom*(128-y):
            raise ValueError(f"第 {seq} 帧像素不匹配")
        checksum = 0xcbf29ce484222325
        for v in data:
            checksum = ((checksum ^ v)*0x100000001b3) % (1<<64)
        if f"DRAW {seq} 128x128 BGRA8 4 次绘制 分界 {x},{y} 摘要 {checksum:016x}" not in log:
            raise ValueError("回读摘要与运行日志不同")
        record = re.search(fr"序列 {seq} 对象 {200+seq} 值 {value} GPU (\d+)\.\.(\d+) 已校验 65536 字节，客体确认", log)
        if not record or int(record[2]) < int(record[1]):
            raise ValueError("对应的客体回复或时间戳不完整")
        records.append(dict(sequence=seq, split=[x,y], fnv64=f"{checksum:016x}",
                            bgra_sha256=hashlib.sha256(data).hexdigest(), gpu_ns=int(record[2])-int(record[1])))
        frames.append(data)
    if len(set(frames)) != 3:
        raise ValueError("存在重复画面")
    (folder/"readback.png").write_bytes(png(frames))
    if textured:
        texture_frames = []
        for i, (size, cmd) in enumerate(((65536,696),(3404,696),(0,568))):
            seq = i+5
            pixels = (folder / f"frame-{seq}.bgra").read_bytes()
            expected = bytearray()
            for row in range(128):
                for col in range(128):
                    if i and 39 <= col <= 75 and 51 <= row <= 73:
                        color = (255,)*4 if col in (39,75) or row in (51,73) else (20,seed,248,255)
                    else:
                        distance = (row-64)**2+(col-64)**2
                        color = (222 if distance % 256 < 128 else 60, row*2, col*2, 255)
                    expected.extend(color)
            if pixels != expected:
                raise ValueError(f"第 {seq} 帧的采样结果不同")
            digest = 0xcbf29ce484222325
            for v in pixels:
                digest = ((digest ^ v)*0x100000001b3) % (1<<64)
            if (f"TEXTURE {seq} 128x128 BGRA8 摘要 {digest:016x}" not in log
                    or not re.search(fr"UPLOAD {seq} 矩形 .* 像素 {size} 命令 {cmd}$",log,re.M)):
                raise ValueError("纹理传输量、命令长度或 GPU 结果不符")
            done = re.search(fr"序列 {seq} 对象 {seq+200} 值 \d+ GPU (\d+)\.\.(\d+) 已校验 65536 字节，客体确认",log)
            if not done or int(done[2])<=int(done[1]):
                raise ValueError("缺少对应 GPU 完成及客体确认")
            records.append(dict(sequence=seq, upload_bytes=size, commands=cmd, fnv64=f"{digest:016x}",
                                bgra_sha256=hashlib.sha256(pixels).hexdigest(), gpu_ns=int(done[2])-int(done[1])))
            texture_frames.append(pixels)
        if texture_frames[0]==texture_frames[1] or texture_frames[1]!=texture_frames[2]:
            raise ValueError("局部更新或零上传复用失败")
        (folder/"texture.png").write_bytes(png(texture_frames))
    return seed, records


if __name__ == "__main__":
    verify(Path(sys.argv[1]))
