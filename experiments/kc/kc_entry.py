"""Mach-O 文件集（kernel collection）中某个 kext 条目的段：python kc_entry.py <kc> <bundle-id 子串>。"""

import struct
import sys

LC_SEGMENT_64 = 0x19
LC_FILESET_ENTRY = 0x80000035


def commands(data, base):
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IiiIIIII", data, base)
    assert magic == 0xFEEDFACF, hex(magic)
    off = base + 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        yield cmd, off, size
        off += size


def entries(data):
    for cmd, off, _ in commands(data, 0):
        if cmd == LC_FILESET_ENTRY:
            vmaddr, fileoff, name_off = struct.unpack_from("<QQI", data, off + 8)
            name = data[off + name_off:data.index(b"\0", off + name_off)].decode()
            yield name, vmaddr, fileoff


def segments(data, fileoff):
    for cmd, off, _ in commands(data, fileoff):
        if cmd == LC_SEGMENT_64:
            name = data[off + 8:off + 24].rstrip(b"\0").decode()
            vmaddr, vmsize, segoff, filesize = struct.unpack_from("<QQQQ", data, off + 24)
            yield name, vmaddr, vmsize, segoff, filesize


LC_SYMTAB = 0x2


def symbols(data, fileoff):
    """条目自己的 LC_SYMTAB：{地址: 名字}（只取已定义的）。"""
    out = {}
    for cmd, off, _ in commands(data, fileoff):
        if cmd == LC_SYMTAB:
            symoff, nsyms, stroff, _ = struct.unpack_from("<IIII", data, off + 8)
            for i in range(nsyms):
                strx, ntype, _, _, value = struct.unpack_from("<IBBHQ", data, symoff + 16 * i)
                if ntype & 0x0E == 0x0E and value:  # N_SECT
                    name = data[stroff + strx:data.index(b"\0", stroff + strx)].decode(errors="replace")
                    out[value] = name
    return out


def kc_base(data):
    return next(a for n, a, *_ in segments(data, 0) if n == "__TEXT")


def chained_target(raw):
    """DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE：(cacheLevel, 目标在该 KC 中的偏移)。"""
    return (raw >> 30) & 3, raw & 0x3FFFFFFF


if __name__ == "__main__":
    data = open(sys.argv[1], "rb").read()
    print("KC segments:", [(n, hex(a)) for n, a, *_ in segments(data, 0)][:6])
    for name, vmaddr, fileoff in entries(data):
        if sys.argv[2] in name:
            print(name, hex(vmaddr), hex(fileoff))
            for seg in segments(data, fileoff):
                print("  %-16s vm %#x +%#x  file %#x +%#x" % seg)
