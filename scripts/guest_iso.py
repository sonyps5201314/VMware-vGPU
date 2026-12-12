"""生成供 x86-64 Tahoe 测试机挂载的只读数据光盘。"""
import hashlib
import argparse
import io
from pathlib import Path
import struct
import pycdlib

ROOT = Path(__file__).resolve().parents[1]
CLIENT = ROOT / "target/guest/x86_64-apple-darwin/release/vgpu-guest"
ISO = ROOT / "artifacts/Tahoe-Client.iso"


def verify_macho(data):
    magic, cpu, _, kind, commands = struct.unpack_from("<5I", data)
    if (magic, cpu, kind) != (0xfeedfacf, 0x1000007, 2):
        raise ValueError("需要 x86-64 Mach-O 可执行文件")
    pos, system, dyld = 32, False, False
    for _ in range(commands):
        cmd, length = struct.unpack_from("<II", data, pos)
        if length < 8 or pos+length > len(data):
            raise ValueError("Mach-O 加载命令不完整")
        if cmd == 12:
            system |= b"/usr/lib/libSystem.B.dylib\x00" in data[pos:pos+length]
        if cmd == 14:
            dyld |= b"/usr/lib/dyld\x00" in data[pos:pos+length]
        pos += length
    if not (system and dyld):
        raise ValueError("缺少系统库或动态加载器")


def generate():
    payload = CLIENT.read_bytes()
    verify_macho(payload)
    digest = hashlib.sha256(payload).hexdigest()
    if ISO.is_file():
        old = pycdlib.PyCdlib()
        old.open(str(ISO))
        current = io.BytesIO()
        old.get_file_from_iso_fp(current, rr_path="/vgpu-guest")
        old.close()
        if current.getvalue() == payload:
            print(f"已有介质的客户端一致 {digest}")
            return
    items = [
        ("/VGPU.BIN;1", "vgpu-guest", payload, 0o100755),
        ("/SHA256.TXT;1", "SHA256.txt", f"{digest}  vgpu-guest\n".encode(), 0o100644),
        ("/README.TXT;1", "README.txt", (
            "VMware-vGPU 客户端实验，x86-64 macOS。\n"
            "RGFX03 验证 GPU 填充、绘制、纹理上传、局部更新和不变帧复用。此程序不安装驱动。\n"
            "cd /Volumes/VGPUCLIENT\nshasum -a 256 -c SHA256.txt\n"
            "./vgpu-guest 宿主VMnet地址:端口 [帧文件]\n"
            "可选文件为 1 到 1024 帧连续无头 128x128 BGRA8，每行 512 字节。\n").encode(), 0o100644),
    ]
    tmp = ISO.with_suffix(".partial")
    iso = pycdlib.PyCdlib()
    iso.new(interchange_level=3, vol_ident="VGPUCLIENT", rock_ridge="1.09", joliet=3)
    for path, name, data, mode in items:
        iso.add_fp(io.BytesIO(data), len(data), iso_path=path, rr_name=name,
                   joliet_path="/"+name, file_mode=mode)
    iso.write(str(tmp))
    iso.close()
    iso.open(str(tmp))
    for _, name, data, _ in items:
        for view in ("joliet_path", "rr_path"):
            result = io.BytesIO()
            iso.get_file_from_iso_fp(result, **{view:"/"+name})
            if result.getvalue() != data:
                raise ValueError(f"光盘回读失败 {name} {view}")
    iso.close()
    tmp.replace(ISO)
    print(f"已验证光盘中的 Mach-O {digest}")


def verify_attached():
    path = Path(r"F:\Virtual Machines\VMware-vGPU-Tahoe26\Tahoe-Client.iso")
    if path.read_bytes() != ISO.read_bytes():
        raise ValueError("挂载光盘与构建光盘不同")
    payload = CLIENT.read_bytes()
    verify_macho(payload)
    expected = hashlib.sha256(payload).hexdigest()
    iso = pycdlib.PyCdlib()
    iso.open(str(path))
    try:
        for view in ("joliet_path", "rr_path"):
            for filename, data in (("vgpu-guest", payload), ("SHA256.txt", f"{expected}  vgpu-guest\n".encode())):
                result = io.BytesIO()
                iso.get_file_from_iso_fp(result, **{view:"/"+filename})
                if result.getvalue() != data:
                    raise ValueError(f"客体光盘内容不符 {filename} {view}")
    finally:
        iso.close()
    print("已核对挂载光盘、Mach-O 和两个文件系统视图", expected)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--verify", action="store_true")
    (verify_attached if parser.parse_args().verify else generate)()
