"""运行中 VMware 虚拟机的客体 RAM：定位 vmx 进程持有的客体内存 section，并给出物理地址布局。

布局（2026-12-22 由 .vmem 中客体 EFI 内存图重建，evidence/2026-12-22/vmem/layout.json）：
低端 RAM 为物理 [0, 3 GiB)，对应 section 偏移 [0, 3 GiB)；其余 RAM 从物理 4 GiB 起，
对应 section 偏移 3 GiB 起。memsize 不超过 3 GiB 时只有低端一段。
"""

import ctypes as C
import ctypes.wintypes as W
import json
import mmap
import subprocess
from pathlib import Path

GiB = 1 << 30
LOW_TOP = 3 * GiB
HIGH_BASE = 4 * GiB
VMX = Path(r"F:\Virtual Machines\VMware-vGPU-Tahoe26\VMware-vGPU-Tahoe26.vmx")

nt = C.WinDLL("ntdll")
k = C.WinDLL("kernel32", use_last_error=True)
k.OpenProcess.restype = W.HANDLE
k.GetCurrentProcess.restype = W.HANDLE
k.DuplicateHandle.argtypes = [W.HANDLE, W.HANDLE, W.HANDLE, C.POINTER(W.HANDLE), W.DWORD, W.BOOL, W.DWORD]
k.CloseHandle.argtypes = [W.HANDLE]
k.MapViewOfFile.restype = C.c_void_p
k.MapViewOfFile.argtypes = [W.HANDLE, W.DWORD, W.DWORD, W.DWORD, C.c_size_t]


def ranges(memsize):
    """(物理地址, 长度, section 偏移) 列表。"""
    low = min(memsize, LOW_TOP)
    out = [(0, low, 0)]
    if memsize > LOW_TOP:
        out.append((HIGH_BASE, memsize - LOW_TOP, LOW_TOP))
    return out


def vmx_process(vmx=VMX):
    """运行该 .vmx 的 vmware-vmx.exe 的 PID。"""
    ps = ("Get-CimInstance Win32_Process -Filter \"Name='vmware-vmx.exe'\" | "
          "Select-Object ProcessId,CommandLine | ConvertTo-Json -Compress")
    rows = json.loads(subprocess.check_output(["pwsh", "-NoProfile", "-Command", ps]) or b"[]")
    rows = rows if isinstance(rows, list) else [rows]
    hits = [r["ProcessId"] for r in rows if str(vmx).lower() in (r["CommandLine"] or "").lower()]
    if len(hits) != 1:
        raise SystemExit(f"找不到唯一运行 {vmx} 的 vmware-vmx.exe：{hits}")
    return hits[0]


class _Entry(C.Structure):  # SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX
    _fields_ = [("Object", C.c_void_p), ("Pid", C.c_size_t), ("Handle", C.c_size_t),
                ("Access", W.ULONG), ("Backtrace", W.USHORT), ("TypeIndex", W.USHORT),
                ("Attributes", W.ULONG), ("Reserved", W.ULONG)]


class _SectionBasic(C.Structure):
    _fields_ = [("Base", C.c_void_p), ("Attributes", W.ULONG), ("Size", C.c_longlong)]


def _handles(pid):
    size = 1 << 22
    while True:
        buf = C.create_string_buffer(size)
        need = W.ULONG()
        st = nt.NtQuerySystemInformation(64, buf, size, C.byref(need)) & 0xFFFFFFFF
        if st == 0xC0000004:
            size = max(size * 2, need.value + 65536)
            continue
        if st:
            raise OSError(f"NtQuerySystemInformation {st:#x}")
        count = C.c_size_t.from_buffer(buf).value
        table = (_Entry * count).from_buffer(buf, 2 * C.sizeof(C.c_size_t))
        return [e.Handle for e in table if e.Pid == pid]


def _type_name(h):
    buf = C.create_string_buffer(1024)
    if nt.NtQueryObject(h, 2, buf, 1024, None) & 0xFFFFFFFF:
        return None
    return C.wstring_at(C.c_void_p.from_buffer(buf, 8).value, C.c_ushort.from_buffer(buf).value // 2)


def guest_ram_section(pid, memsize):
    """复制 vmx 进程中大小等于 memsize 的 Section 句柄（同等权限），返回本进程句柄。"""
    proc = k.OpenProcess(0x0040, False, pid)  # PROCESS_DUP_HANDLE
    if not proc:
        raise OSError(f"OpenProcess({pid}) 失败 {C.get_last_error()}")
    me, found = k.GetCurrentProcess(), []
    try:
        for value in _handles(pid):
            dup = W.HANDLE()
            if not k.DuplicateHandle(proc, value, me, C.byref(dup), 0, False, 2):
                continue
            info = _SectionBasic()
            if (_type_name(dup) == "Section" and
                    not nt.NtQuerySection(dup, 0, C.byref(info), C.sizeof(info), None) and
                    info.Size == memsize):
                found.append(dup.value)
            else:
                k.CloseHandle(dup)
    finally:
        k.CloseHandle(proc)
    if len(found) != 1:
        for h in found:
            k.CloseHandle(h)
        raise SystemExit(f"vmx 中大小为 {memsize} 的 Section 数为 {len(found)}，应为 1")
    return found[0]


def map_whole(section, memsize):
    """把整个客体 RAM section 映射为本进程可读写视图，进程退出前不解除。"""
    base = k.MapViewOfFile(section, 0x0002 | 0x0004, 0, 0, memsize)
    if not base:
        raise OSError(f"MapViewOfFile 失败 {C.get_last_error()}")
    return base


def same_as_file(base, vmem, samples=64):
    """抽样比较 section 视图与 .vmem 文件的只读视图，确认是同一块客体 RAM。"""
    with open(vmem, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        step = len(m) // samples
        return all(C.string_at(base + i * step, 4096) == m[i * step:i * step + 4096]
                   for i in range(samples))
