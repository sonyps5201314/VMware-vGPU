"""由宿主 GDB 执行，仅在 64 位内核执行上下文中采集帧指针链。"""

import json

import gdb


def kernel(address):
    return 0xFFFF800000000000 <= address <= 0xFFFFFFFFFFFFFFFF


def collect(thread):
    thread.switch()
    frame = gdb.newest_frame()

    def reg(name):
        return int(frame.read_register(name)) & ((1 << 64) - 1)

    cs, pc, sp, fp = map(reg, ("cs", "rip", "rsp", "rbp"))
    result = {"thread": thread.num, "name": thread.name, "cs": cs, "pc": hex(pc)}
    if cs & 3 or not kernel(pc) or not kernel(sp):
        result["end"] = "outside-kernel"
        return result

    result.update(sp=hex(sp), fp=hex(fp), frames=[])
    prior = sp
    for _ in range(32):
        # 不扫描栈数据寻找疑似指针，遇到栈切换、未保留帧指针或不可读页时停止。
        if fp == 0 or fp % 8 or fp < prior or fp - sp >= 16384:
            result["end"] = "frame-boundary"
            break
        try:
            pair = bytes(thread.inferior.read_memory(fp, 16))
        except gdb.error:
            result["end"] = "unreadable"
            break
        address = int.from_bytes(pair[8:], "little")
        if not kernel(address):
            result["end"] = "return-boundary"
            break
        result["frames"].append(hex(address))
        prior, fp = fp + 16, int.from_bytes(pair[:8], "little")
    else:
        result["end"] = "limit"
    return result


try:
    cpus = [collect(t) for t in gdb.selected_inferior().threads()]
    print("JK_CPU " + json.dumps(cpus))
finally:
    gdb.execute("detach")
    print("JK_DETACHED")
