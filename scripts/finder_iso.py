"""为安装后的客体制作可双击的测试光盘，不替换正在运行的虚拟机介质。"""
import argparse
import hashlib
import io
import ipaddress
from pathlib import Path
import plistlib
import pycdlib
from guest_iso import CLIENT, ROOT, verify_macho

APP = "VMware vGPU.app"
ISO = ROOT / "artifacts" / "Tahoe-Probe.iso"
DISPLAY_ISO = ROOT / "artifacts" / "Tahoe-Display.iso"
DISPLAY_BINARY = ROOT / "target" / "display" / "x86_64-apple-darwin" / "release" / "vgpu-guest"
EXE = "vgpu-guest"


def check_endpoint(value):
    host, sep, port = value.partition(":")
    addr = ipaddress.IPv4Address(host)
    nets = ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "127.0.0.0/8")
    if not any(addr in ipaddress.IPv4Network(n) for n in nets):
        raise ValueError("只接受宿主机私有或回环地址")
    if sep != ":" or not port.isdecimal() or not 1 <= int(port) <= 65535:
        raise ValueError("需要有效的端口")
    return f"{addr}:{int(port)}"


def contents(endpoint, display=False):
    binary = (DISPLAY_BINARY if display else CLIENT).read_bytes()
    verify_macho(binary)
    info = dict(CFBundleName="VMware vGPU", CFBundleDisplayName="VMware vGPU",
                CFBundleExecutable=EXE, CFBundleIdentifier="local.vmware-vgpu.probe",
                CFBundleInfoDictionaryVersion="6.0", CFBundlePackageType="APPL",
                CFBundleVersion="3", CFBundleShortVersionString="0.3", LSMinimumSystemVersion="13.0",
                NSLocalNetworkUsageDescription="向已指定的 Windows 宿主发送测试图形命令和测试纹理，接收 GPU 回读结果。")
    if display:
        info.update(CFBundleVersion="6",CFBundleShortVersionString="0.6")
    items = [
        ("VGPU_APP/CONTENTS/INFO.PLT", f"{APP}/Contents/Info.plist", plistlib.dumps(info), 0o100644),
        ("VGPU_APP/CONTENTS/MACOS/VGPU", f"{APP}/Contents/MacOS/{EXE}", binary, 0o100755),
        ("VGPU_APP/CONTENTS/RES/ENDPOINT.TXT", f"{APP}/Contents/Resources/endpoint.txt",
         (endpoint+"\n").encode(), 0o100644),
        ("SHA256.TXT", "SHA256.txt", (hashlib.sha256(binary).hexdigest()+"  "+EXE+"\n").encode(), 0o100644),
    ]
    if display:
        items.append(("VGPU_APP/CONTENTS/RES/RETURN.TXT", f"{APP}/Contents/Resources/return.txt",
                      b"RGFX06\n", 0o100644))
    return items


def verify(path, files):
    disk = pycdlib.PyCdlib()
    disk.open(str(path))
    try:
        for _, name, data, mode in files:
            for view in ("rr_path", "joliet_path"):
                fp = io.BytesIO()
                disk.get_file_from_iso_fp(fp, **{view:"/"+name})
                if data != fp.getvalue():
                    raise ValueError(f"光盘内容不一致 {name}")
            record = disk.get_record(rr_path="/"+name)
            if record.rock_ridge.get_file_mode() != mode:
                raise ValueError(f"光盘文件权限不符 {name}")
    finally:
        disk.close()


def build(endpoint,display=False):
    output = DISPLAY_ISO if display else ISO
    items = contents(check_endpoint(endpoint),display)
    disk = pycdlib.PyCdlib()
    disk.new(interchange_level=3,vol_ident="VGPUDISPLAY" if display else "VGPUPROBE",rock_ridge="1.09",joliet=3)
    for raw, name in (("VGPU_APP",APP),("VGPU_APP/CONTENTS",APP+"/Contents"),
                      ("VGPU_APP/CONTENTS/MACOS",APP+"/Contents/MacOS"),
                      ("VGPU_APP/CONTENTS/RES",APP+"/Contents/Resources")):
        disk.add_directory(iso_path="/"+raw, rr_name=Path(name).name, joliet_path="/"+name)
    for raw, name, data, mode in items:
        disk.add_fp(io.BytesIO(data),len(data),iso_path="/"+raw+";1",rr_name=Path(name).name,
                    joliet_path="/"+name,file_mode=mode)
    part = output.with_suffix(".partial")
    disk.write(str(part))
    disk.close()
    verify(part,items)
    part.replace(output)
    print(f"已制作 {output}，目标 {endpoint}，Mach-O SHA256 {hashlib.sha256(items[1][2]).hexdigest()}")


if __name__ == "__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("endpoint", type=check_endpoint)
    parser.add_argument("--verify",action="store_true")
    parser.add_argument("--display",action="store_true")
    args=parser.parse_args()
    if args.verify:
        verify(DISPLAY_ISO if args.display else ISO,contents(args.endpoint,args.display))
        print("Finder 测试光盘、目标地址和执行权限均匹配")
    else:
        build(args.endpoint,args.display)
