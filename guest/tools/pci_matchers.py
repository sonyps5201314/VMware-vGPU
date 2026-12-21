"""列出客体中会匹配 VMware 合成 nub（1234:5247，子系统 1af4:1100，类 0x038000）的 IOPCIDevice 驱动个性。

在客体中运行：python3 pci_matchers.py。只读 /System/Library/Extensions 与 /Library/Extensions 下的 Info.plist。
匹配规则与 nub 的 matchPropertyTable 相同：IOPCIMatch（主或次 ID）、IOPCIPrimaryMatch、
IOPCISecondaryMatch、IOPCIClassMatch，值形如 "0xV[&0xM]"，空格分隔多项。
"""

import glob
import plistlib

PRIMARY = 0x5247 << 16 | 0x1234
SECONDARY = 0x1100 << 16 | 0x1AF4
CLASS = 0x038000 << 8


def ids_match(spec, value):
    for token in str(spec).split():
        v, _, m = token.partition("&")
        try:
            v, m = int(v, 16), int(m, 16) if m else 0xFFFFFFFF
        except ValueError:
            continue
        if value & m == v & m:
            return True
    return False


def matches(p):
    if p.get("IOProviderClass") != "IOPCIDevice":
        return False
    keys = {k: p[k] for k in ("IOPCIMatch", "IOPCIPrimaryMatch", "IOPCISecondaryMatch", "IOPCIClassMatch") if k in p}
    if not keys:
        return False
    if "IOPCIMatch" in keys and not (ids_match(keys["IOPCIMatch"], PRIMARY) or ids_match(keys["IOPCIMatch"], SECONDARY)):
        return False
    return all(ids_match(keys[k], v) for k, v in (("IOPCIPrimaryMatch", PRIMARY), ("IOPCISecondaryMatch", SECONDARY),
                                                     ("IOPCIClassMatch", CLASS)) if k in keys)


for path in sorted(set(glob.glob("/System/Library/Extensions/**/Info.plist", recursive=True) +
                       glob.glob("/Library/Extensions/**/Info.plist", recursive=True))):
    try:
        info = plistlib.load(open(path, "rb"))
    except Exception:
        continue
    for name, p in (info.get("IOKitPersonalities") or {}).items():
        if isinstance(p, dict) and matches(p):
            spec = {k: p[k] for k in p if k.startswith(("IOPCI", "IOMatchCategory", "IOProbeScore", "IOName", "IOProperty"))}
            print(f"{p.get('CFBundleIdentifier', info.get('CFBundleIdentifier'))} {name} {p.get('IOClass')} {spec}")
