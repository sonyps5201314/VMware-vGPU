"""宿主端：从 vmware-vmx.exe 复制客体内存 section 句柄，验证宿主→客体写入。

1. 只读映射 .vmem，定位 guest_marker 的页（与 host_scan.py 相同）。
2. 枚举 vmx 进程句柄，复制其中大小等于客体内存的 Section（DUPLICATE_SAME_ACCESS）。
3. 只映射探针页所在的 64 KiB 窗口，与文件视图逐字节比对后，只写探针页的 host 字段。

用法：python host_dup.py <vmx PID> <vmem 路径> <nonce 十六进制> <写入值>
"""

import argparse
import ctypes
import ctypes.wintypes as W
import json
import mmap
import struct
import time

MAGIC = b"JKVMEMPROBE-v1\0\0"
nt = ctypes.WinDLL("ntdll")
k = ctypes.WinDLL("kernel32", use_last_error=True)
k.OpenProcess.restype = W.HANDLE
k.GetCurrentProcess.restype = W.HANDLE
k.MapViewOfFile.restype = ctypes.c_void_p
k.MapViewOfFile.argtypes = [W.HANDLE, W.DWORD, W.DWORD, W.DWORD, ctypes.c_size_t]
k.UnmapViewOfFile.argtypes = [ctypes.c_void_p]
k.DuplicateHandle.argtypes = [W.HANDLE, W.HANDLE, W.HANDLE, ctypes.POINTER(W.HANDLE), W.DWORD, W.BOOL, W.DWORD]
k.CloseHandle.argtypes = [W.HANDLE]


class Entry(ctypes.Structure):  # SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX
    _fields_ = [("Object", ctypes.c_void_p), ("Pid", ctypes.c_size_t), ("Handle", ctypes.c_size_t),
                ("Access", W.ULONG), ("Backtrace", W.USHORT), ("TypeIndex", W.USHORT),
                ("Attributes", W.ULONG), ("Reserved", W.ULONG)]


class SectionBasic(ctypes.Structure):
    _fields_ = [("Base", ctypes.c_void_p), ("Attributes", W.ULONG), ("Size", ctypes.c_longlong)]


def handles(pid):
    size = 1 << 22
    while True:
        buf = ctypes.create_string_buffer(size)
        need = W.ULONG()
        st = nt.NtQuerySystemInformation(64, buf, size, ctypes.byref(need)) & 0xFFFFFFFF
        if st == 0xC0000004:  # STATUS_INFO_LENGTH_MISMATCH
            size = max(size * 2, need.value + 65536)
            continue
        assert st == 0, hex(st)
        count = ctypes.c_size_t.from_buffer(buf).value
        table = (Entry * count).from_buffer(buf, 2 * ctypes.sizeof(ctypes.c_size_t))
        return [(e.Handle, e.Access, e.TypeIndex) for e in table if e.Pid == pid]


def type_name(h):
    buf = ctypes.create_string_buffer(1024)
    if nt.NtQueryObject(h, 2, buf, 1024, None) & 0xFFFFFFFF:
        return None
    length = ctypes.c_ushort.from_buffer(buf).value
    ptr = ctypes.c_void_p.from_buffer(buf, 8).value
    return ctypes.wstring_at(ptr, length // 2)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pid", type=int)
    ap.add_argument("vmem")
    ap.add_argument("nonce")
    ap.add_argument("value", type=int)
    o = ap.parse_args()
    needle = MAGIC + bytes.fromhex(o.nonce)
    with open(o.vmem, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        at = m.find(needle)
        assert at != -1 and m.find(needle, at + 1) == -1, "探针页未唯一命中"
        guest_size = len(m)
        proc = k.OpenProcess(0x0040, False, o.pid)  # PROCESS_DUP_HANDLE
        assert proc, f"OpenProcess 失败 {ctypes.get_last_error()}"
        sections = []
        me = k.GetCurrentProcess()
        for value, access, _ in handles(o.pid):
            dup = W.HANDLE()
            if not k.DuplicateHandle(proc, value, me, ctypes.byref(dup), 0, False, 2):
                continue
            try:
                if type_name(dup) != "Section":
                    continue
                info = SectionBasic()
                if nt.NtQuerySection(dup, 0, ctypes.byref(info), ctypes.sizeof(info), None):
                    continue
                sections.append(dict(handle=hex(value), access=hex(access), size=info.Size))
                if info.Size != guest_size:
                    continue
                window = at & ~0xFFFF
                view = k.MapViewOfFile(dup, 0x0002 | 0x0004, window >> 32, window & 0xFFFFFFFF, 0x10000)
                if not view:
                    sections[-1]["map_error"] = ctypes.get_last_error()
                    continue
                try:
                    page = at - window
                    same = ctypes.string_at(view + page, 4096) == m[at:at + 4096]
                    sections[-1]["matches_file_view"] = same
                    if same:
                        host = view + page + len(needle) + 8
                        ctypes.c_uint64.from_address(host).value = o.value
                        time.sleep(0.5)
                        sections[-1]["file_view_sees_write"] = struct.unpack_from(
                            "<Q", m, at + len(needle) + 8)[0] == o.value
                finally:
                    k.UnmapViewOfFile(view)
            finally:
                k.CloseHandle(dup)
        k.CloseHandle(proc)
        print(json.dumps(dict(offset=at, guest_size=guest_size, section_count=len(sections),
                              guest_ram_sections=[s for s in sections if s["size"] == guest_size]),
                         indent=1))


if __name__ == "__main__":
    main()
