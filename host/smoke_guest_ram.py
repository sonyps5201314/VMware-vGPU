"""冒烟测试：把运行中 Tahoe 虚拟机的客体 RAM 交给新版 Reims 宿主库，创建无窗口设备后释放。

只读写本进程对客体 RAM 的视图，不修改客体内存内容。结果写入 evidence/<日期>/guest-ram/。
桌面启动器 "VMware-vGPU 客体内存冒烟测试.cmd" 调用本脚本。
"""

import ctypes as C
import json
import msvcrt
import os
import sys
import time
import traceback
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import guest_ram  # noqa: E402
import rvg  # noqa: E402

OUT = rvg.ROOT / "evidence" / datetime.now().strftime("%Y-%m-%d") / "guest-ram"


def run(result):
    vmx_text = guest_ram.VMX.read_text(encoding="utf-8-sig")
    memsize = int(next(l for l in vmx_text.splitlines() if l.startswith("memsize")).split('"')[1]) << 20
    vmem = next(guest_ram.VMX.parent.glob("*.vmem"))
    pid = guest_ram.vmx_process()
    section = guest_ram.guest_ram_section(pid, memsize)
    base = guest_ram.map_whole(section, memsize)
    result.update(vmx_pid=pid, memsize=memsize, section_matches_vmem=guest_ram.same_as_file(base, vmem))
    if not result["section_matches_vmem"]:
        raise SystemExit("section 视图与 .vmem 不一致，停止")

    layout = guest_ram.ranges(memsize)
    n = len(layout)
    ranges = (rvg.MemoryRange * n)(*[rvg.MemoryRange(gpa, length, base + off) for gpa, length, off in layout])
    files = (rvg.MemoryRangeFile * n)(*[rvg.MemoryRangeFile(section, 0, off) for _, _, off in layout])
    memory_map = rvg.MemoryMap(ranges, n)
    config = rvg.Config(struct_size=C.sizeof(rvg.Config), memory_map=C.pointer(memory_map),
                        memory_files=files, headless_mode_width=1920, headless_mode_height=1080)
    result["ranges"] = [dict(physical=hex(g), length=hex(l), section_offset=hex(o)) for g, l, o in layout]

    lib = rvg.load()
    device = C.c_void_p()
    t0 = time.perf_counter()
    status = lib.rvg_graphics_device_create(C.byref(config), C.byref(device))
    result.update(create_status=status, create_message=lib.rvg_status_message(status).decode(),
                  create_seconds=round(time.perf_counter() - t0, 3))
    if status:
        return
    read = lambda off: lib.rvg_graphics_device_mmio_read(device, off)
    size = C.c_uint64()
    lib.rvg_graphics_device_region(device, C.byref(size))
    result.update(magic_ok=read(rvg.REG_MAGIC) == rvg.RGFX_MAGIC, version=read(rvg.REG_VERSION),
                  region_size=size.value)
    lib.rvg_graphics_device_release(device)
    result["released"] = True


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    # 库的日志走 stderr（Rust 每次写都取 STD_ERROR_HANDLE）：重定向到证据目录，窗口里只显示结论。
    log = open(OUT / "library.log", "w", encoding="utf-8")
    os.dup2(log.fileno(), 2)
    C.windll.kernel32.SetStdHandle(C.c_uint32(-12 & 0xFFFFFFFF), C.c_void_p(msvcrt.get_osfhandle(2)))
    result = dict(started=datetime.now().isoformat(timespec="seconds"))
    try:
        run(result)
    except BaseException as e:  # 记录任何失败，便于远程查看
        result["error"] = f"{type(e).__name__}: {e}"
        result["traceback"] = traceback.format_exc()
    ok = result.get("released") and result.get("magic_ok")
    result["passed"] = bool(ok)
    (OUT / "result.json").write_text(json.dumps(result, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")
    print(json.dumps({k: v for k, v in result.items() if k != "traceback"}, indent=1, ensure_ascii=False))
    print("\n通过" if ok else "\n失败，详情见 " + str(OUT))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
