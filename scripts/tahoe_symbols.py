"""只读取当前 Tahoe 的 XNU 和项目驱动符号，用启动内核集合的实际布局解析宿主采样。"""

import bisect
import re
import struct
import uuid

from prepare_tahoe import check

XNU = "/System/Library/Kernels/kernel"
BOOT = "/System/Library/KernelCollections/BootKernelExtensions.kc"
AUX = "/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
DRIVERS = ("JKVgpuBridge", "JKVgpuAccelerator", "JKVgpuCatalog", "JKVgpuMetal")


def read_at(f, offset, length):
    check(0 <= length <= 8 * 1024 * 1024, "符号数据长度异常")
    f.seek(offset)
    data = f.read(length)
    check(len(data) == length, "Mach-O 数据不完整")
    return data


def commands(f, off=0):
    magic, cpu, _, _, count, size, _, _ = struct.unpack("<8I", read_at(f, off, 32))
    check(magic == 0xFEEDFACF and cpu == 0x1000007 and count <= 4096, "需要 Tahoe 的 x86_64 Mach-O")
    raw = read_at(f, off + 32, size)
    i = 0
    for _ in range(count):
        tag, length = struct.unpack_from("<II", raw, i)
        check(length >= 8 and i + length <= size, "Mach-O 命令越界")
        yield tag, raw[i : i + length]
        i += length
    check(i == size, "Mach-O 命令表尺寸不符")


def entries(f):
    result = {}
    for tag, row in commands(f):
        if tag == 0x80000035:
            vm, file, start = struct.unpack_from("<QQI", row, 8)
            check(32 <= start < len(row) and b"\0" in row[start:], "内核集合条目不完整")
            key = row[start:].split(b"\0", 1)[0].decode()
            check(key not in result, "内核集合条目重复")
            result[key] = (vm, file)
    return result


def boundaries(data):
    offset = 0
    bits = 0
    delta = 0
    for byte in data:
        delta |= (byte & 127) << bits
        if byte & 128:
            bits += 7
            check(bits < 64, "函数边界编码无效")
        else:
            if not delta:
                return
            offset += delta
            yield offset
            bits = 0
            delta = 0
    check(not bits, "函数边界不完整")


def metadata(f, off=0):
    result = {}
    for tag, row in commands(f, off):
        if tag == 0x1B:
            result["uuid"] = str(uuid.UUID(bytes=row[8:24])).upper()
        elif tag == 0x19 and row[8:24].rstrip(b"\0") == b"__TEXT":
            base = struct.unpack_from("<Q", row, 24)[0]
            result["base"] = base
            for i in range(struct.unpack_from("<I", row, 64)[0]):
                s = 72 + 80 * i
                if row[s : s + 16].rstrip(b"\0") == b"__text":
                    start, n = struct.unpack_from("<QQ", row, s + 32)
                    result["text"] = [start - base, start - base + n]
        elif tag == 0x26:
            result["starts"] = list(boundaries(read_at(f, *struct.unpack_from("<II", row, 8))))
    check({"uuid", "base", "text"} <= result.keys(), "内核或扩展缺少可核对的代码段")
    return result


def symbols(g, s, path, kc, entry, loaded):
    base, offset = entry
    current = metadata(kc, offset)
    with s.open(path, "rb") as f:
        standalone = metadata(f)
    check(
        current["uuid"] == standalone["uuid"] == loaded["uuid"]
        and base == current["base"]
        and current["text"] == standalone["text"],
        "磁盘文件、内核集合、已加载 UUID 或代码区不匹配",
    )
    text = g.read("/usr/bin/xcrun", "nm", "-arch", "x86_64", "-n", path)
    names = {}
    for m in re.finditer(r"^([0-9a-fA-F]{16}) [tT] (\S+)", text, re.MULTILINE):
        addr = int(m[1], 16) - standalone["base"]
        if current["text"][0] <= addr < current["text"][1]:
            names[addr] = m[2]
    starts = current.get("starts") or sorted(names)
    check(starts and names and starts == sorted(starts), "符号或函数起点缺失")
    return {
        "uuid": current["uuid"],
        "base": loaded["base"],
        "file_base": standalone["base"],
        "collection_base": base,
        "text": current["text"],
        "starts": starts,
        "names": {str(k): v for k, v in names.items()},
        "has_function_starts": "starts" in current,
    }


def build(g, console):
    boot = g.boot()
    uid = g.read("/usr/sbin/sysctl", "-n", "kern.uuid").upper()
    kernel = g.read("/usr/bin/uname", "-v")
    check(
        console.get("kernel_version") == kernel and console.get("boot_time") and "slide" in console,
        "没有当前内核对应的串口输出",
    )
    loaded = g.read("/usr/bin/kmutil", "showloaded", admin=True)
    modules = {}
    for line in loaded.splitlines():
        vals = line.split()
        if len(vals) >= 8 and vals[2].startswith("0x") and vals[3].startswith("0x"):
            modules[vals[5]] = {
                "base": int(vals[2], 16),
                "size": int(vals[3], 16),
                "uuid": vals[7].upper(),
            }
    result = {
        "boot": boot,
        "kernel_version": kernel,
        "kernel_uuid": uid,
        "images": {},
        "modules": modules,
        "boot_time": console["boot_time"],
        "slide": console["slide"],
    }
    with g.ssh.open_sftp() as s, s.open(BOOT, "rb") as kc, s.open(AUX, "rb") as aux:
        directory = entries(kc)
        key = "com.apple.kernel"
        result["images"][key] = symbols(
            g, s, XNU, kc, directory[key], {"uuid": uid, "base": directory[key][0]}
        )
        matches = sum(
            name in modules and modules[name]["base"] == row[0] for name, row in directory.items()
        )
        check(matches > 3, "启动集合与已加载模块的地址不一致")
        result["matched_boot_modules"] = matches
        local = entries(aux)
        shifts = set()
        for name in DRIVERS:
            bundle = "local.jk." + name
            path = f"/Library/Extensions/{name}.kext/Contents/MacOS/{name}"
            if bundle not in modules:
                continue
            result["images"][bundle] = symbols(g, s, path, aux, local[bundle], modules[bundle])
            shifts.add(modules[bundle]["base"] - local[bundle][0])
        check(len(shifts) <= 1, "辅助内核集合布局不一致")
    check(boot == g.boot(), "生成符号期间客体已重启")
    return result


def lookup(relative, index, same_boot):
    for name, image in index["images"].items():
        offset = relative - image["base"]
        if not image["text"][0] <= offset < image["text"][1]:
            continue
        if not same_boot and name != "com.apple.kernel":
            continue
        starts = image["starts"]
        i = bisect.bisect_right(starts, offset) - 1
        info = {"image": name, "offset": hex(offset), "uuid": image["uuid"]}
        if i >= 0 and str(starts[i]) in image["names"]:
            info["symbol"] = image["names"][str(starts[i])]
            info["delta"] = offset - starts[i]
            info["basis"] = (
                "function_start" if image["has_function_starts"] else "nearest_text_symbol"
            )
        return info
    if same_boot:
        for name, img in index["modules"].items():
            if img["base"] <= relative < img["base"] + img["size"]:
                return {
                    "image": name,
                    "offset": hex(relative - img["base"]),
                    "uuid": img["uuid"],
                    "basis": "module_only",
                }
    return {}


def resolve(data, index):
    console = data["console"]
    check(
        console.get("kernel_version") == index["kernel_version"]
        and "slide" in console
        and console.get("boot_time"),
        "内核版本或本次引导偏移未核实",
    )
    slide = int(console["slide"], 16)
    same_boot = console["boot_time"] == index["boot_time"] and console["slide"] == index["slide"]
    result = {
        "same_boot": same_boot,
        "boot": index["boot"] if same_boot else None,
        "kernel_uuid": index["kernel_uuid"],
        "cpus": [],
    }
    for item in data["threads"]:
        cpu = {"thread": item["thread"], "end": item["end"], "trace": []}
        if item["end"] != "outside-kernel":
            for i, pc in enumerate([item["pc"], *item["frames"]]):
                # 栈中的地址在调用指令之后，归属判断取返回位置的前一字节。
                offset = int(pc, 16) - slide - int(i > 0)
                match = lookup(offset, index, same_boot)
                if not same_boot and match:
                    match["provisional"] = True
                cpu["trace"].append({"address": pc, **match})
        result["cpus"].append(cpu)
    return result
