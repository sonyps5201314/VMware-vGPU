"""用固定版本 OC4VM 和 Apple 恢复介质创建独立的 Tahoe 测试机。"""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import zipfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / "artifacts"
RELEASE = "3.0.1"
OC = CACHE / "oc4vm" / f"oc4vm-{RELEASE}.zip"
MEDIA = CACHE / "tahoe"
DMG = MEDIA / "tahoe.dmg"
CHUNKS = MEDIA / "tahoe.chunklist"
ARCHIVE_HASH = "143b947e6d538a8b635a9c919e611705b03356964a7cfcbbe96e923e54dc1dbb"
DMG_HASH = "edddd0d5869caaa12e29e6996a04f11590280580976a119dbd42c24fa62fe18e"
LIST_HASH = "06f7c498f856341f467ba1faedf2717fb2c172ae0aff4658a1467cbf46b711f9"
VDISK = Path(r"C:\Program Files\VMware\VMware Workstation\vmware-vdiskmanager.exe")
NAME = "VMware-vGPU-Tahoe26"
TEMPLATE = ("macos.nvram", "macos.vmdk", "macos.vmx", "opencore.iso", "opencore.vmdk")
CLIENT = CACHE / "Tahoe-Client.iso"
DISC = ('sata0:2.present = "TRUE"\n'
        'sata0:2.deviceType = "cdrom-image"\n'
        'sata0:2.fileName = "Tahoe-Client.iso"\n'
        'sata0:2.startConnected = "TRUE"\n')


def check(ok, message):
    if not ok:
        raise ValueError(message)


def tahoe_password():
    """测试机本地账号密码：优先取 TAHOE_PASSWORD 环境变量，否则在终端交互输入。不落盘。"""
    import getpass
    import os

    return os.environ.get("TAHOE_PASSWORD") or getpass.getpass("Tahoe local account: ")


def interactive():
    """已由 TAHOE_PASSWORD 提供密码时，不再要求在终端中运行。"""
    import os
    import sys

    return bool(os.environ.get("TAHOE_PASSWORD")) or sys.stdin.isatty()


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def cache():
    OC.parent.mkdir(parents=True, exist_ok=True)
    MEDIA.mkdir(parents=True, exist_ok=True)
    if not OC.exists():
        url = f"https://github.com/DrDonk/OC4VM/releases/download/{RELEASE}/{OC.name}"
        part = OC.with_suffix(".part")
        subprocess.run(["curl.exe", "-fLSs", "--retry", "3", "-o", part, url], check=True)
        check(digest(part) == ARCHIVE_HASH, "OC4VM 发布包校验失败")
        part.rename(OC)
    check(digest(OC) == ARCHIVE_HASH, "OC4VM 发布包与锁定版本不符")
    if not DMG.exists() and not CHUNKS.exists():
        with zipfile.ZipFile(OC) as z:
            for name in ("recoveryOS.exe", "macrecovery.exe"):
                (MEDIA / name).write_bytes(z.read("tools/windows/" + name))
        with (MEDIA / "download.log").open("wb") as log:
            subprocess.run([MEDIA / "recoveryOS.exe"], input=b"7\n0\n", cwd=MEDIA,
                           stdout=log, stderr=subprocess.STDOUT, timeout=3600, check=True)
    check(digest(CHUNKS) == LIST_HASH, "Apple 已更换恢复镜像或下载不完整，请核实版本后更新两项摘要")
    check(digest(DMG) == DMG_HASH, "Tahoe 恢复镜像校验失败")
    data = CHUNKS.read_bytes()
    magic, header, count, offset, end = struct.unpack_from("<4sI4xQQQ", data)
    check(magic == b"CNKL" and header == offset and end == offset + count * 36, "分块清单格式错误")
    with DMG.open("rb") as src:
        for i in range(count):
            size, expected = struct.unpack_from("<I32s", data, offset + 36*i)
            check(hashlib.sha256(src.read(size)).digest() == expected, f"第 {i+1} 块损坏")
        check(not src.read(1), "分块清单未覆盖全部数据")
    print(f"已验证 OC4VM {RELEASE} 和 Apple Tahoe 恢复镜像的 {count} 个块")


def expand(target):
    # 此处仅支持已核验的 Tahoe 26.6.2 UDIF 布局，其他编码和不连续区间均停止。
    with DMG.open("rb") as src, target.open("xb") as out:
        src.seek(-512, 2)
        tail = src.read(512)
        check(tail[:4] == b"koly", "缺少 UDIF 尾部")
        offset, size = struct.unpack_from(">QQ", tail, 216)
        sectors, = struct.unpack_from(">Q", tail, 492)
        src.seek(offset)
        table = plistlib.loads(src.read(size))["resource-fork"]["blkx"]
        for entry in table:
            block = entry["Data"]
            first, length, base = struct.unpack_from(">QQQ", block, 8)
            check(block[:4] == b"mish" and out.tell() == first * 512, "分区顺序不符")
            crc = 0
            for kind, _, pos, n, start, compressed in struct.iter_unpack(">IIQQQQ", block[204:]):
                if kind == 0xffffffff:
                    break
                check(out.tell() == 512 * (first + pos), "分区内偏移不符")
                if kind == 2:
                    out.seek(512*n, 1)
                    continue
                check(kind in (1, 0x80000005), "不支持的恢复镜像压缩格式")
                src.seek(base + start)
                data = src.read(compressed)
                if kind != 1:
                    data = zlib.decompress(data)
                check(len(data) == n*512, "解压长度不符")
                out.write(data)
                crc = zlib.crc32(data, crc)
            check(out.tell() == 512*(first+length), "分区长度不符")
            expected, = struct.unpack_from(">I", block, 72)
            check(crc == expected, f"{entry['Name']} CRC 校验失败")
            print(f"{entry['Name']} 计算 CRC {crc:08x}，记录值 {expected:08x}")
        check(out.tell() == sectors*512, "恢复盘总长度不符")
    return sectors


def attach(vm):
    check(not any(vm.glob("*.lck")) and not any(vm.glob("*.vmss")), "已有虚拟机锁或挂起状态")
    check(CLIENT.is_file(), "请先构建客户端镜像")
    vmx = vm / "macos.vmx"
    stamp = vm / "initial-sha256.json"
    iso = vm / CLIENT.name
    settings = vmx.read_bytes()
    if stamp.exists():
        verify(vm)
    if b"sata0:2." in settings:
        check(DISC.encode() in settings.replace(b"\r\n", b"\n") and stamp.exists(),
              "已有光盘配置不属于测试机，保留原件")
        if digest(iso) != digest(CLIENT):
            hashes = json.loads(stamp.read_text(encoding="utf-8"))
            backup = CACHE / "client-backups" / hashes[CLIENT.name]
            backup.mkdir(parents=True, exist_ok=True)
            for original in (stamp, iso):
                saved = backup / original.name
                if not saved.exists():
                    shutil.copy2(original, saved)
                check(digest(saved) == digest(original), "旧光盘备份核对失败")
            hashes[CLIENT.name] = digest(CLIENT)
            tmp = iso.with_suffix(".new")
            with tmp.open("xb") as out:
                out.write(CLIENT.read_bytes())
            check(digest(tmp) == hashes[CLIENT.name], "新光盘复制失败")
            temp_stamp = stamp.with_suffix(".new")
            with temp_stamp.open("x", encoding="utf-8") as out:
                json.dump(hashes, out, indent=2)
            tmp.replace(iso)
            try:
                temp_stamp.replace(stamp)
            except OSError:
                shutil.copyfile(backup / iso.name, iso)
                raise
            verify(vm)
        return
    check(not iso.exists(), "已有同名介质")
    if stamp.exists():
        backup = CACHE / "initial-without-client"
        backup.mkdir(exist_ok=False)
        for p in (stamp, vmx):
            shutil.copy2(p, backup / p.name)
    shutil.copyfile(CLIENT, iso)
    check(digest(iso) == digest(CLIENT), "客户端介质复制失败")
    vmx.write_bytes(settings + DISC.encode())
    if stamp.exists():
        hashes = json.loads(stamp.read_text())
        hashes.update({p.name: digest(p) for p in (vmx, iso)})
        stamp.write_text(json.dumps(hashes, indent=2), encoding="utf-8")
        verify(vm)


def create(vm):
    cache()
    check(not vm.exists(), f"已有目录，拒绝覆盖 {vm}")
    check(shutil.disk_usage(vm.parent).free > 10*1024**3, "准备恢复盘需要至少 10 GiB 空间")
    staging = vm.with_name(vm.name + ".building")
    staging.mkdir()
    with zipfile.ZipFile(OC) as z:
        for filename in TEMPLATE:
            (staging / filename).write_bytes(z.read("vmware/intel/" + filename))
    vmx = staging / "macos.vmx"
    lines = vmx.read_text(encoding="utf-8-sig").splitlines()
    lines = [s for s in lines if not s.startswith(("displayName ", "ulm.disableMitigations ", "sata0:1."))]
    lines.extend([f'displayName = "{NAME}"', 'sata0:1.present = "TRUE"',
                  'sata0:1.fileName = "Tahoe-Recovery.vmdk"', 'sata0:1.mode = "independent-nonpersistent"',
                  'sata0:1.startConnected = "TRUE"'])
    vmx.write_text("\n".join(lines) + "\n", encoding="utf-8")
    if CLIENT.is_file():
        attach(staging)
    sectors = expand(staging / "Tahoe-Recovery-flat.vmdk")
    (staging / "Tahoe-Recovery.vmdk").write_text(
        '# Disk DescriptorFile\nversion=1\nencoding="UTF-8"\nCID=26060200\nparentCID=ffffffff\n'
        'createType="monolithicFlat"\n\n'
        f'RW {sectors} FLAT "Tahoe-Recovery-flat.vmdk" 0\n\n'
        '# The Disk Data Base\n#DDB\nddb.adapterType = "lsilogic"\n'
        f'ddb.geometry.cylinders = "{sectors//(255*63)}"\n'
        'ddb.geometry.heads = "255"\nddb.geometry.sectors = "63"\n', encoding="ascii")
    manifest = {p.name: digest(p) for p in staging.iterdir() if p.is_file()}
    (staging / "initial-sha256.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    verify(staging)
    staging.rename(vm)
    print("已创建", vm / "macos.vmx")


def verify(vm):
    manifest = json.loads((vm / "initial-sha256.json").read_text(encoding="utf-8"))
    vmx = (vm / "macos.vmx").read_text(encoding="utf-8")
    if CLIENT.name in manifest or "sata0:2." in vmx:
        check(DISC in vmx and digest(vm / CLIENT.name) == manifest[CLIENT.name], "客户端光盘校验失败")
    for file in (*TEMPLATE, "Tahoe-Recovery.vmdk", "Tahoe-Recovery-flat.vmdk"):
        check(digest(vm / file) == manifest[file], f"初始文件已改变 {file}")
    with (vm / "Tahoe-Recovery-flat.vmdk").open("rb") as disk:
        for pos in (512, -512):
            disk.seek(pos, 0 if pos > 0 else 2)
            hdr = bytearray(disk.read(512))
            size, crc = struct.unpack_from("<II", hdr, 12)
            hdr[16:20] = bytes(4)
            check(hdr[:8] == b"EFI PART" and zlib.crc32(hdr[:size]) == crc, "GPT 校验失败")
    for disk in ("macos.vmdk", "opencore.vmdk", "Tahoe-Recovery.vmdk"):
        subprocess.run([VDISK, "-e", vm / disk], check=True)
    print("初始文件、主备 GPT 和三条磁盘链已验证")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--vm", type=Path, default=Path(r"F:\Virtual Machines") / NAME)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--verify", action="store_true", help="仅核对首次启动前的文件")
    mode.add_argument("--attach-client", action="store_true", help="在首次启动前挂载只读客户端光盘")
    args = parser.parse_args()
    (verify if args.verify else attach if args.attach_client else create)(args.vm.resolve())
