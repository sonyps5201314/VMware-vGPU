"""为 IDA 生成名字表：System KC 的 __BRANCH_GOTS 槽 → boot KC 符号；几个基类的 vtable 偏移 → 方法名。

python kc_names.py <boot.kc> <system.kc> <out.json>
"""

import json
import struct
import sys

from kc_entry import chained_target, entries, kc_base, segments, symbols

boot = open(sys.argv[1], "rb").read()
system = open(sys.argv[2], "rb").read()
bbase = kc_base(boot)
# 链式指针的目标相对 KC 的最低段（__HIB），不是 __TEXT。
low = min(a for _, a, *_ in segments(boot, 0))

# boot KC 中所有条目的符号（内核、IOPCIFamily 等），按 KC 内偏移。
by_off = {}
for name, vmaddr, fileoff in entries(boot):
    for addr, sym in symbols(boot, fileoff).items():
        by_off.setdefault(addr - bbase, sym)

gots = {}
for name, vmaddr, vmsize, segoff, filesize in segments(system, 0):
    if name == "__BRANCH_GOTS":
        for i in range(filesize // 8):
            raw = struct.unpack_from("<Q", system, segoff + 8 * i)[0]
            level, target = chained_target(raw)
            if level == 0 and low + target - bbase in by_off:
                gots[vmaddr + 8 * i] = by_off[low + target - bbase]

# boot KC 文件中 vmaddr 与文件偏移的对应（段表）。
bsegs = [(a, s, o) for _, a, s, o, _ in segments(boot, 0)]


def boot_file_off(addr):
    for a, s, o in bsegs:
        if a <= addr < a + s:
            return o + (addr - a)
    raise KeyError(hex(addr))


vtables = {}
for cls in ("9IOService", "15IORegistryEntry", "11IOPCIDevice", "8OSObject"):
    sym = "__ZTV" + cls
    addr = next((a for a, n in ((a + bbase, n) for a, n in by_off.items()) if n == sym), None)
    if addr is None:
        continue
    off = boot_file_off(addr) + 16  # 跳过 offset-to-top 与 RTTI
    table = {}
    for slot in range(700):
        # boot KC 中的指针已是绝对地址。
        raw = struct.unpack_from("<Q", boot, off + 8 * slot)[0]
        if raw == 0:
            break
        if raw - bbase in by_off:
            table[8 * slot] = by_off[raw - bbase]
    vtables[cls] = table

json.dump({"gots": {hex(k): v for k, v in gots.items()}, "vtables": vtables}, open(sys.argv[3], "w"), indent=0)
print(len(gots), "GOT 槽;", {k: len(v) for k, v in vtables.items()})
