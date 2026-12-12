"""仅启动自有 UEFI 测试机，串口对接本地 Reims 宿主，客体自行关机。"""
import hashlib
import json
import os
from pathlib import Path
import secrets
import struct
import subprocess
import time
from verify_draw import verify

ROOT = Path(__file__).resolve().parents[1]
VM = Path(r"F:\Virtual Machines\VMware-vGPU-WireProbe")
VMX = VM / "wire.vmx"
RUN = Path(r"C:\Program Files\VMware\VMware Workstation\vmrun.exe")
EFI = ROOT / "target/efi/x86_64-unknown-uefi/release/vgpu-efi-probe.efi"
HOST = ROOT / "target/release/guest-host.exe"
SECTORS = 65536
START = 2048
CONFIG = r'''.encoding = "UTF-8"
config.version = "8"
virtualHW.version = "21"
displayName = "VMware-vGPU-WireProbe"
guestOS = "other-64"
firmware = "efi"
numvcpus = "1"
memsize = "512"
floppy0.present = "FALSE"
ethernet0.present = "FALSE"
usb.present = "FALSE"
sound.present = "FALSE"
sata0.present = "TRUE"
sata0:0.present = "TRUE"
sata0:0.fileName = "wire.vmdk"
serial0.present = "TRUE"
serial0.startConnected = "TRUE"
serial0.fileType = "pipe"
serial0.fileName = "\\.\pipe\vmware-vgpu-wire-probe"
serial0.pipe.endPoint = "server"
serial0.tryNoRxLoss = "TRUE"
serial0.yieldOnMsrRead = "TRUE"
'''


def image(efi):
    if not efi.startswith(b"MZ") or len(efi) > 1024*1024:
        raise ValueError("UEFI 文件无效")
    disk = bytearray(SECTORS*512)
    struct.pack_into("<B3sB3sII", disk, 446, 0x80, b"\x20\x21\x00", 0xef,
                     b"\xfe\xff\xff", START, SECTORS-START)
    disk[510:512] = b"\x55\xaa"
    part = memoryview(disk)[512*START:]
    struct.pack_into("<3s8sHBHBHHBHHHIIBBBI11s8s", part, 0, b"\xeb\x3c\x90", b"MSDOS5.0",
                     512, 2, 1, 2, 512, SECTORS-START, 0xf8, 128, 63, 255, START, 0,
                     0x80, 0, 0x29, 20261213, b"VGPU PROBE ", b"FAT16   ")
    part[510:512] = b"\x55\xaa"
    fat = bytearray(128*512)
    n = (len(efi)+1023)//1024
    entries = [0xfff8, 0xffff, 0xffff, 0xffff, *range(5, 4+n), 0xffff]
    struct.pack_into(f"<{len(entries)}H", fat, 0, *entries)
    part[512:129*512] = fat
    part[129*512:257*512] = fat
    root = 257*512
    data = root+32*512

    def entry(pos, name, cluster, size=0):
        struct.pack_into("<11sB14xHI", part, pos, name.ljust(11,b" "), 32 if size else 16, cluster, size)
    entry(root, b"EFI", 2)
    for pos, cluster, name in [(data, 2, b"BOOT"), (data+1024, 3, b"BOOTX64 EFI")]:
        entry(pos, b".", cluster)
        entry(pos+32, b"..", 0 if cluster == 2 else 2)
        entry(pos+64, name, cluster+1, 0 if cluster == 2 else len(efi))
    part[data+2048:data+2048+len(efi)] = efi
    return disk


def running():
    r = subprocess.run([RUN,"-T","ws","list"], capture_output=True, check=True)
    return str(VMX).lower().encode() in r.stdout.lower()


def prepare():
    if running():
        raise RuntimeError("测试机仍在运行，保留当前状态")
    efi = EFI.read_bytes()
    stamp = VM / "wire-probe.json"
    if not VM.exists():
        VM.mkdir()
        VMX.write_text(CONFIG, encoding="utf-8")
        (VM / "wire.vmdk").write_text(
            '# Disk DescriptorFile\nversion=1\nencoding="UTF-8"\nCID=ac260001\nparentCID=ffffffff\n'
            'createType="monolithicFlat"\n\nRW 65536 FLAT "wire-flat.vmdk" 0\n'
            '\n# The Disk Data Base\n#DDB\nddb.adapterType = "lsilogic"\n'
            'ddb.geometry.cylinders = "4"\nddb.geometry.heads = "255"\nddb.geometry.sectors = "63"\n',
            encoding="ascii")
        (VM / "wire-flat.vmdk").write_bytes(image(efi))
        stamp.write_text(json.dumps({"efi_sha256": hashlib.sha256(efi).hexdigest(),
                                     "image_sha256": hashlib.sha256((VM / "wire-flat.vmdk").read_bytes()).hexdigest()}))
    info = json.loads(stamp.read_text())
    flat = VM / "wire-flat.vmdk"
    if info["image_sha256"] != hashlib.sha256(flat.read_bytes()).hexdigest():
        raise RuntimeError("已有启动盘改动，保留原文件")
    if info["efi_sha256"] != hashlib.sha256(efi).hexdigest():
        if any(VM.glob("*.lck")) or any(VM.glob("*.vmss")) or any(VM.glob("*.vmsn")):
            raise RuntimeError("虚拟机有锁、挂起状态或快照，保留原文件")
        saved = ROOT / "artifacts" / f"prior-efi-{time.time_ns()}"
        saved.mkdir()
        (saved / stamp.name).write_bytes(stamp.read_bytes())
        (saved / flat.name).write_bytes(flat.read_bytes())
        raw = image(efi)
        info = {"efi_sha256": hashlib.sha256(efi).hexdigest(),
                "image_sha256": hashlib.sha256(raw).hexdigest()}
        tmp = VM / "wire-new.tmp"
        with tmp.open("xb") as f:
            f.write(raw)
        tmp.replace(flat)
        stamp.write_text(json.dumps(info))
    print(VMX, info, flush=True)


def run():
    prepare()
    seed = secrets.randbelow(127)+1
    folder=ROOT / "artifacts" / f"wire-{time.time_ns()}"
    folder.mkdir(parents=True)
    print(folder, flush=True)
    log=folder / "host.log"
    with log.open("wb") as out, subprocess.Popen([HOST,str(seed),"--vmware"],stderr=out,stdout=out,
            env={**os.environ, "VGPU_CAPTURE_DIR":str(folder)}) as proc:
        try:
            subprocess.run([RUN,"-T","ws","start",VMX,"nogui"],check=True,timeout=60)
            rc=proc.wait(timeout=75)
            for _ in range(16):
                if not running():
                    break
                time.sleep(1)
            data=log.read_text(encoding="utf8",errors="replace")
            print("\n".join(x for x in data.splitlines() if not x.startswith("reims-vgpu:"))[:1500])
            if (rc or "RGFXPASS" not in data or running() or data.count("客体确认") != 7
                    or data.count("DRAW ") != 3 or "RGFX03" not in data or data.count("TEXTURE ")!=3):
                raise RuntimeError(f"跨 VM 测试未通过，宿主返回 {rc}，请核对 {log}")
        finally:
            if proc.poll() is None:
                proc.kill()
            if (VM/"vmware.log").exists():
                (folder/"vmware.log").write_bytes((VM/"vmware.log").read_bytes())
    verify(folder)


if __name__ == "__main__":
    run()
