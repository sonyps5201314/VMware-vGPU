"""为 OC4VM 制作离线盘。只创建新文件，不接盘、不开机、不修改 VMX。"""
import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess
from uuid import UUID
import zlib

import fetch_full
from prepare_tahoe import CHUNKS, DMG_HASH, ROOT, VDISK, check, digest
from tahoe_runtime import VM

TOOL = ROOT / "target/media/release/tahoe-media.exe"
SCRIPT = ROOT / "offline-media/install-macos.sh"
IMAGE = VM / "Tahoe-26.7.3-25G342.img"
DESCRIPTOR = IMAGE.with_suffix(".vmdk")
REPORT = IMAGE.with_suffix(".json")
PARTITIONS = (("macOS Installer", "48465300-0000-11aa-aa11-00306543ecac"),
              ("macOS Recovery", "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7"))


def read(src, pos, size):
    src.seek(pos)
    data = src.read(size)
    check(len(data) == size, "读到磁盘末尾")
    return data


def partitions(src, sectors):
    mbr = read(src, 0, 512)
    check(mbr[510:] == b"\x55\xaa" and mbr[450] == 0xee, "保护 MBR 不符")
    tables = []
    for cur, alt, entries in [(1, sectors-1, 2), (sectors-1, 1, sectors-33)]:
        hdr = bytearray(read(src, 512*cur, 512))
        size, crc = struct.unpack_from("<II", hdr, 12)
        hdr[16:20] = bytes(4)
        check(hdr[:8] == b"EFI PART" and size == 92 and zlib.crc32(hdr[:size]) == crc,
              "GPT 头 CRC 不符")
        check(struct.unpack_from("<4Q", hdr, 24) == (cur, alt, 34, sectors-34),
              "GPT 主备地址不符")
        at, n, width, expected = struct.unpack_from("<QIII", hdr, 72)
        check((at, n, width) == (entries, 128, 128), "GPT 分区表地址不符")
        table = read(src, at*512, n*width)
        check(zlib.crc32(table) == expected, "GPT 分区表 CRC 不符")
        tables.append((hdr[56:72], table))
    check(tables[0] == tables[1] and not any(table[256:]), "主备 GPT 不同或存在额外分区")
    offsets = []
    first = 2048
    for i, (label, kind) in enumerate(PARTITIONS):
        entry = table[i*128:(i+1)*128]
        start, last = struct.unpack_from("<QQ", entry, 32)
        check(str(UUID(bytes_le=entry[:16])) == kind and
              entry[56:].decode("utf-16-le").rstrip("\0") == label, "分区名或类型不符")
        check(first == start <= last < sectors-33, "分区范围不符")
        first = last+1
        offsets.append((start*512, first*512))
    check(first == sectors-2048, "镜像尾部保留空间不符")
    return offsets


def installer_files(src, start, end, boot_test=False):
    # 此生成器的 HFS+ 目录只有一个叶节点，各文件的数据仅占一个连续区间。
    header = read(src, start+1024, 512)
    check(header[:2] == b"H+" and header == read(src, end-1024, 512), "HFS+ 主备卷头不同")
    block, total = struct.unpack_from(">II", header, 40)
    check(block == 4096 and total*block == end-start, "HFS+ 块数不符")
    catalog = start + block*struct.unpack_from(">I", header, 288)[0]
    leaf = read(src, catalog+block, block)
    check(leaf[8:10] == b"\xff\x01", "未找到 HFS+ 叶节点")
    files = {}
    label = None
    count = struct.unpack_from(">H", leaf, 10)[0]
    check(count == (4 if boot_test else 6), "HFS+ 目录条数不符")
    for i in range(count):
        at = struct.unpack_from(">H", leaf, block-2*i-2)[0]
        length, parent, units = struct.unpack_from(">HIH", leaf, at)
        name = leaf[at+8:at+8+2*units].decode("utf-16-be")
        record = at + 2 + length
        kind = struct.unpack_from(">H", leaf, record)[0]
        if kind == 1 and parent == 1:
            label = name
        if kind == 2 and parent == 2:
            size, first, blocks = struct.unpack_from(">Q8xII", leaf, record+88)
            pos = start + first*block
            check(blocks == (size+block-1)//block and pos+size <= end-block,
                  "HFS+ 文件范围不符")
            files[name] = (pos, size)
    expected = {SCRIPT.name} if boot_test else {SCRIPT.name, "InstallAssistant.pkg"}
    check(label == "Installer" and set(files) == expected,
          "Installer 卷目录不符")
    check(read(src, *files[SCRIPT.name]) == SCRIPT.read_bytes(), "盘内安装脚本不符")
    return files


def recovery_files(src, start, end):
    sector = read(src, start, 512)
    bps, spc, reserved, copies = struct.unpack_from("<HBHB", sector, 11)
    sectors, fat_size, root = struct.unpack_from("<II4xI", sector, 32)
    check(bps == 512 and sectors*bps == end-start and copies == 2 and
          sector[82:90] == b"FAT32   " and sector[510:] == b"\x55\xaa", "FAT32 卷头不符")
    check(0 < fat_size*bps <= 16*1024**2 and 0 < spc <= 128, "FAT32 表长异常")
    fat_start = start+reserved*bps
    fat = read(src, fat_start, fat_size*bps)
    check(fat == read(src, fat_start+len(fat), len(fat)), "FAT 表副本不一致")
    data = fat_start+len(fat)*copies
    unit = spc*bps

    def offset(cluster):
        pos = data+(cluster-2)*unit
        check(cluster >= 2 and pos+unit <= end, "FAT32 簇号异常")
        return pos

    def directory(cluster):
        buf = read(src, offset(cluster), unit)
        names = []
        result = {}
        for i in range(0, len(buf), 32):
            entry = buf[i:i+32]
            if not entry[0]:
                break
            if entry[11] == 15:
                names.insert(0, entry[1:11]+entry[14:26]+entry[28:32])
                continue
            if names:
                name = b"".join(names).decode("utf-16-le").split("\0")[0]
                first = struct.unpack_from("<H", entry, 20)[0] << 16
                lo, n = struct.unpack_from("<HI", entry, 26)
                result[name] = (first | lo, n)
                names.clear()
        return result

    sub, _ = directory(root)["com.apple.recovery.boot"]
    files = {}
    for name, (first, n) in directory(sub).items():
        count = (n+unit-1)//unit
        check(count > 0 and offset(first)+n <= end, "FAT32 文件范围错误")
        for i in range(first, first+count):
            link = struct.unpack_from("<I", fat, i*4)[0] & 0x0fffffff
            check(link >= 0x0ffffff8 if i+1 == first+count else link == i+1, "FAT32 文件链不符")
        files[name] = (offset(first), n)
    check(set(files) == {"BaseSystem.dmg", "BaseSystem.chunklist"}, "恢复目录不符")
    check(read(src, *files["BaseSystem.chunklist"]) == CHUNKS.read_bytes(), "恢复清单不符")
    return files


def descriptor(sectors, image=IMAGE):
    return ('# Disk DescriptorFile\nversion=1\nencoding="UTF-8"\nCID=26070342\n'
            'parentCID=ffffffff\ncreateType="monolithicFlat"\n\n'
            f'RW {sectors} FLAT "{image.name}" 0\n\n'
            '# The Disk Data Base\n#DDB\nddb.adapterType = "lsilogic"\n'
            f'ddb.geometry.cylinders = "{sectors//(255*63)}"\n'
            'ddb.geometry.heads = "255"\nddb.geometry.sectors = "63"\n')


def inspect(path, layout):
    size, pkg, dmg = layout
    check(path.stat().st_size == size and size % 512 == 0, "镜像总长度不符")
    with path.open("rb") as src:
        main, boot = partitions(src, size//512)
        files = installer_files(src, *main) | recovery_files(src, *boot)
        check(files["InstallAssistant.pkg"] == (pkg, fetch_full.SIZE) and
              files["BaseSystem.dmg"] == (dmg, 960530321), "卷内文件与分区计划不符")
        check(read(src, pkg, 4) == b"xar!" and read(src, dmg+960530321-512, 4) == b"koly",
              "未找到 XAR 或 DMG 标识")
    return files


def main(verify, directory=VM):
    image = directory / IMAGE.name
    disk = directory / DESCRIPTOR.name
    report = directory / REPORT.name
    plan = subprocess.check_output([TOOL, "--plan"], text=True)
    size, pkg, dmg = map(int, plan.split()[1:])
    check(not any(directory.glob(disk.name+"*.lck")), "离线盘正在使用")
    if not verify:
        check(not any(x.exists() for x in (image, disk, report)), "目标已存在，保留原件")
        check(shutil.disk_usage(directory).free > size+12*1024**3, "宿主空间不足")
        result = subprocess.run([TOOL, image], stdout=subprocess.PIPE, encoding="utf8", check=True)
        print(result.stdout, flush=True)
        pkg_hash = next(line.split()[1] for line in result.stdout.splitlines() if line.startswith("package "))
    else:
        prior = json.loads(report.read_bytes())
        pkg_hash = prior["package_sha256"]
    files = inspect(image, (size, pkg, dmg))
    content = descriptor(size//512, image)
    if not verify:
        with disk.open("x", encoding="ascii", newline="\n") as f:
            f.write(content)
    check(disk.read_text("ascii") == content, "VMDK 指向有误")
    subprocess.run([VDISK, "-e", disk], check=True)
    record = dict(version="26.7.3", build="25G342", recovery="26.6.2 (25G83)",
                  package_sha256=pkg_hash, recovery_sha256=DMG_HASH, image_bytes=size,
                  image_sha256=digest(image), descriptor_sha256=digest(disk),
                  paths={k:dict(offset=v[0], bytes=v[1]) for k,v in files.items()})
    if verify:
        check(prior == record, "离线盘与制盘记录不一致")
    else:
        with report.open("x", encoding="utf8") as f:
            json.dump(record, f, indent=2)
            f.write("\n")
    print(json.dumps(record, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--directory", type=Path, default=VM, help="含 IMG、VMDK 和 JSON 的介质目录")
    args = parser.parse_args()
    main(args.verify, args.directory)
