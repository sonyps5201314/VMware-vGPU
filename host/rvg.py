"""Reims 宿主库 C API（reims_vgpu.h，RvgGraphicsDeviceConfig 第 9 版）的 ctypes 绑定。"""

import ctypes as C
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DLL = ROOT / "target/reims/release/reims_vgpu_c.dll"

RGFX_MAGIC = 1481000786
REG_MAGIC, REG_VERSION, REG_REGION_SIZE_LO, REG_REGION_SIZE_HI = 0, 4, 20, 24


class MemoryRange(C.Structure):
    _fields_ = [("physical_address", C.c_uint64), ("physical_length", C.c_uint64),
                ("host_address", C.c_void_p)]


class MemoryMap(C.Structure):
    _fields_ = [("ranges", C.POINTER(MemoryRange)), ("range_count", C.c_size_t)]


class MemoryRangeFile(C.Structure):  # Windows 形式：section 句柄
    _fields_ = [("handle", C.c_void_p), ("flags", C.c_uint32), ("offset", C.c_uint64)]


class Config(C.Structure):
    _fields_ = [
        ("struct_size", C.c_uint32), ("callbacks", C.c_void_p), ("window", C.c_void_p),
        ("memory_map", C.POINTER(MemoryMap)), ("memory_files", C.POINTER(MemoryRangeFile)),
        ("guest_arch", C.c_uint32), ("doorbell_pages", C.c_uint32), ("display_count", C.c_uint32),
        ("display_windows", C.c_void_p), ("pool_physical_address", C.c_uint64),
        ("pool_physical_length", C.c_uint64), ("pool_host_memory", C.c_uint32),
        ("headless_mode_width", C.c_uint16), ("headless_mode_height", C.c_uint16),
        ("headless_modes", C.c_void_p), ("connected_displays", C.c_uint32),
    ]


def load(path=DLL):
    lib = C.CDLL(str(path))
    lib.rvg_graphics_device_create.argtypes = [C.POINTER(Config), C.POINTER(C.c_void_p)]
    lib.rvg_graphics_device_create.restype = C.c_uint32
    lib.rvg_graphics_device_release.argtypes = [C.c_void_p]
    lib.rvg_graphics_device_region.argtypes = [C.c_void_p, C.POINTER(C.c_uint64)]
    lib.rvg_graphics_device_region.restype = C.c_void_p
    lib.rvg_graphics_device_mmio_read.argtypes = [C.c_void_p, C.c_uint64]
    lib.rvg_graphics_device_mmio_read.restype = C.c_uint32
    lib.rvg_status_message.argtypes = [C.c_uint32]
    lib.rvg_status_message.restype = C.c_char_p
    return lib
