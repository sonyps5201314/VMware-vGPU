"""新版 Reims 宿主库冒烟测试：无窗口、无客体内存映射地创建设备，读寄存器后释放。

用法：python smoke.py [dll 路径]
输出 JSON：MAGIC/VERSION/FEATURES/REGION_SIZE 寄存器、rvg_graphics_device_region 的大小。
"""

import ctypes as C
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "host"))
import rvg  # noqa: E402

DLL = Path(sys.argv[1]) if len(sys.argv) > 1 else rvg.DLL


def main():
    lib = rvg.load(DLL)
    config = rvg.Config(struct_size=C.sizeof(rvg.Config), headless_mode_width=1920, headless_mode_height=1080)
    device = C.c_void_p()
    status = lib.rvg_graphics_device_create(C.byref(config), C.byref(device))
    result = dict(dll=str(DLL), config_size=C.sizeof(rvg.Config), status=status,
                  message=lib.rvg_status_message(status).decode())
    if status == 0:
        read = lambda off: lib.rvg_graphics_device_mmio_read(device, off)
        size = C.c_uint64()
        base = lib.rvg_graphics_device_region(device, C.byref(size))
        result.update(
            magic=read(rvg.REG_MAGIC), magic_ok=read(rvg.REG_MAGIC) == rvg.RGFX_MAGIC,
            version=read(rvg.REG_VERSION), features=(read(12) << 32) | read(8), status_reg=read(16),
            region_size_reg=(read(rvg.REG_REGION_SIZE_HI) << 32) | read(rvg.REG_REGION_SIZE_LO),
            region_base_page_aligned=base is not None and base % 4096 == 0,
            region_size=size.value)
        lib.rvg_graphics_device_release(device)
    print(json.dumps(result, indent=1))
    return 0 if status == 0 and result.get("magic_ok") else 1


if __name__ == "__main__":
    sys.exit(main())
