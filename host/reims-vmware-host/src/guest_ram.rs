//! 运行中 VMware 虚拟机的客体 RAM：vmx 进程持有的客体内存 section，映射为本进程可读写视图。
//!
//! 布局（evidence/2026-12-22/vmem/layout.json，由客体 EFI 内存图重建）：物理 [0, 3 GiB) 对应
//! section 偏移 [0, 3 GiB)；其余 RAM 从物理 4 GiB 起，对应 section 偏移 3 GiB 起。

use std::ffi::c_void;
use std::path::Path;
use std::{fs, io, mem, ptr};

use windows_sys::Win32::Foundation::{CloseHandle, DUPLICATE_SAME_ACCESS, DuplicateHandle, HANDLE};
use windows_sys::Win32::System::Diagnostics::ToolHelp::{
    CreateToolhelp32Snapshot, PROCESSENTRY32W, Process32FirstW, Process32NextW, TH32CS_SNAPPROCESS,
};
use windows_sys::Win32::System::Memory::{FILE_MAP_READ, FILE_MAP_WRITE, MapViewOfFile};
use crate::say;
use windows_sys::Win32::System::Threading::{
    GetCurrentProcess, OpenProcess, PROCESS_DUP_HANDLE, PROCESS_QUERY_LIMITED_INFORMATION,
    PROCESS_SYNCHRONIZE,
};

pub const GIB: u64 = 1 << 30;
const LOW_TOP: u64 = 3 * GIB;
const HIGH_BASE: u64 = 4 * GIB;

#[link(name = "ntdll", kind = "raw-dylib")]
unsafe extern "system" {
    fn NtQuerySystemInformation(class: u32, info: *mut c_void, len: u32, ret: *mut u32) -> i32;
    fn NtQueryObject(h: HANDLE, class: u32, info: *mut c_void, len: u32, ret: *mut u32) -> i32;
    fn NtQuerySection(h: HANDLE, class: u32, info: *mut c_void, len: usize, ret: *mut usize) -> i32;
    fn NtQueryInformationProcess(h: HANDLE, class: u32, info: *mut c_void, len: u32, ret: *mut u32) -> i32;
}

const SYSTEM_EXTENDED_HANDLE_INFORMATION: u32 = 64;
const OBJECT_TYPE_INFORMATION: u32 = 2;
const SECTION_BASIC_INFORMATION: u32 = 0;
const PROCESS_COMMAND_LINE_INFORMATION: u32 = 60;
const STATUS_INFO_LENGTH_MISMATCH: i32 = 0xC000_0004_u32 as i32;

#[repr(C)]
struct HandleEntry {
    object: *mut c_void,
    pid: usize,
    handle: usize,
    access: u32,
    backtrace: u16,
    type_index: u16,
    attributes: u32,
    reserved: u32,
}

#[repr(C)]
struct SectionBasic {
    base: *mut c_void,
    attributes: u32,
    size: i64,
}

#[repr(C)]
struct UnicodeString {
    length: u16,
    maximum: u16,
    buffer: *const u16,
}

/// 关闭时释放的句柄。
pub struct Handle(pub HANDLE);

impl Drop for Handle {
    fn drop(&mut self) {
        // SAFETY: 句柄为本进程所有，只关闭一次。
        unsafe { CloseHandle(self.0) };
    }
}

// SAFETY: 内核句柄可在任意线程使用。
unsafe impl Send for Handle {}
unsafe impl Sync for Handle {}

/// .vmx 中的 memsize（MiB）换算为字节。
pub fn memsize(vmx: &Path) -> io::Result<u64> {
    let text = fs::read_to_string(vmx)?;
    text.lines()
        .filter_map(|l| l.split_once('='))
        .find(|(k, _)| k.trim().eq_ignore_ascii_case("memsize"))
        .and_then(|(_, v)| v.trim().trim_matches('"').parse::<u64>().ok())
        .map(|mib| mib << 20)
        .ok_or_else(|| io::Error::other(format!("{} 中没有 memsize", vmx.display())))
}

/// (物理地址, 长度, section 偏移)：memsize 字节客体 RAM 的各段。
pub fn ram_ranges(memsize: u64) -> Vec<(u64, u64, u64)> {
    let mut out = vec![(0, memsize.min(LOW_TOP), 0)];
    if memsize > LOW_TOP {
        out.push((HIGH_BASE, memsize - LOW_TOP, LOW_TOP));
    }
    out
}

/// 物理地址在 section 中的偏移；不在 RAM 中时为 None。
pub fn section_offset(memsize: u64, physical: u64, length: u64) -> Option<u64> {
    ram_ranges(memsize)
        .into_iter()
        .find(|&(p, l, _)| physical >= p && physical + length <= p + l)
        .map(|(p, _, off)| off + (physical - p))
}

/// 运行该 .vmx 的 vmware-vmx.exe：返回 PID 和可等待其退出、可复制其句柄的进程句柄。
pub fn vmx_process(vmx: &Path) -> io::Result<(u32, Handle)> {
    let mut hits = vmx_processes(vmx)?;
    match hits.len() {
        1 => Ok(hits.pop().unwrap()),
        n => Err(io::Error::other(format!("运行 {} 的 vmware-vmx.exe 有 {n} 个，应为 1（需管理员权限）", vmx.display()))),
    }
}

/// 运行该 .vmx 的 vmware-vmx.exe 有几个（常驻时据此等虚拟机开机）。
pub fn vmx_count(vmx: &Path) -> io::Result<usize> {
    Ok(vmx_processes(vmx)?.len())
}

/// 按进程号打开 vmware-vmx（`--vmx-pid`）：权限同 vmx_process。命令行里没有 `vmx` 的路径时只提醒，
/// 不拒绝（启动器从 vmx 的命令行取的路径，两边本应一致）。
pub fn open_vmx(pid: u32, vmx: &Path) -> io::Result<Handle> {
    // SAFETY: 普通 Win32 调用；失败返回 NULL。
    let h = unsafe { OpenProcess(VMX_ACCESS, 0, pid) };
    if h.is_null() {
        return Err(io::Error::last_os_error());
    }
    let h = Handle(h);
    let want = vmx.to_string_lossy().to_lowercase();
    if !command_line(h.0).is_some_and(|c| c.to_lowercase().contains(&want)) {
        say!("提醒：进程 {pid} 的命令行里没有 {}", vmx.display());
    }
    Ok(h)
}

/// 复制句柄、查命令行、等它退出。
const VMX_ACCESS: u32 = PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SYNCHRONIZE;

fn vmx_processes(vmx: &Path) -> io::Result<Vec<(u32, Handle)>> {
    let want = vmx.to_string_lossy().to_lowercase();
    let mut hits = Vec::new();
    for pid in pids_named("vmware-vmx.exe")? {
        // SAFETY: 普通 Win32 调用；失败返回 NULL。
        let h = unsafe { OpenProcess(VMX_ACCESS, 0, pid) };
        if h.is_null() {
            continue;
        }
        let h = Handle(h);
        if command_line(h.0).is_some_and(|c| c.to_lowercase().contains(&want)) {
            hits.push((pid, h));
        }
    }
    Ok(hits)
}

fn pids_named(name: &str) -> io::Result<Vec<u32>> {
    // SAFETY: 快照句柄由 Handle 关闭；PROCESSENTRY32W 按要求设好 dwSize。
    unsafe {
        let snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if snap.is_null() || snap as isize == -1 {
            return Err(io::Error::last_os_error());
        }
        let snap = Handle(snap);
        let mut e: PROCESSENTRY32W = mem::zeroed();
        e.dwSize = size_of::<PROCESSENTRY32W>() as u32;
        let mut out = Vec::new();
        let mut ok = Process32FirstW(snap.0, &mut e);
        while ok != 0 {
            let len = e.szExeFile.iter().position(|&c| c == 0).unwrap_or(e.szExeFile.len());
            if String::from_utf16_lossy(&e.szExeFile[..len]).eq_ignore_ascii_case(name) {
                out.push(e.th32ProcessID);
            }
            ok = Process32NextW(snap.0, &mut e);
        }
        Ok(out)
    }
}

fn command_line(process: HANDLE) -> Option<String> {
    let mut buf = vec![0u64; 8192];
    let mut ret = 0u32;
    // SAFETY: 缓冲区 8 字节对齐；成功时以 UNICODE_STRING 开头，其 Buffer 指向缓冲区内。
    unsafe {
        let st = NtQueryInformationProcess(
            process,
            PROCESS_COMMAND_LINE_INFORMATION,
            buf.as_mut_ptr().cast(),
            (buf.len() * 8) as u32,
            &mut ret,
        );
        if st < 0 {
            return None;
        }
        let s = &*(buf.as_ptr() as *const UnicodeString);
        let chars = std::slice::from_raw_parts(s.buffer, usize::from(s.length) / 2);
        Some(String::from_utf16_lossy(chars))
    }
}

/// 复制 vmx 进程中大小恰为 `size` 的唯一 Section 句柄（同等权限）。
pub fn guest_ram_section(pid: u32, process: &Handle, size: u64) -> io::Result<Handle> {
    let mut found = Vec::new();
    for value in handles_of(pid)? {
        let mut dup: HANDLE = ptr::null_mut();
        // SAFETY: 从 vmx 进程复制到本进程；失败时跳过。
        let ok = unsafe {
            DuplicateHandle(process.0, value as HANDLE, GetCurrentProcess(), &mut dup, 0, 0, DUPLICATE_SAME_ACCESS)
        };
        if ok == 0 {
            continue;
        }
        let dup = Handle(dup);
        if type_name(dup.0).as_deref() == Some("Section") && section_size(dup.0) == Some(size) {
            found.push(dup);
        }
    }
    match found.len() {
        1 => Ok(found.pop().unwrap()),
        n => Err(io::Error::other(format!("vmx 中大小为 {size:#x} 的 Section 有 {n} 个，应为 1"))),
    }
}

fn handles_of(pid: u32) -> io::Result<Vec<usize>> {
    let mut size = 1usize << 22;
    loop {
        let mut buf = vec![0u64; size / 8];
        let mut need = 0u32;
        // SAFETY: 缓冲区按 8 字节对齐，长度如实给出。
        let st = unsafe {
            NtQuerySystemInformation(SYSTEM_EXTENDED_HANDLE_INFORMATION, buf.as_mut_ptr().cast(), size as u32, &mut need)
        };
        if st == STATUS_INFO_LENGTH_MISMATCH {
            size = (size * 2).max(need as usize + (1 << 16));
            continue;
        }
        if st < 0 {
            return Err(io::Error::other(format!("NtQuerySystemInformation {st:#x}")));
        }
        let count = buf[0] as usize;
        // SAFETY: 表头为两个 usize（数量、保留），其后是 count 个条目，均在缓冲区内。
        let table = unsafe { std::slice::from_raw_parts(buf.as_ptr().add(2) as *const HandleEntry, count) };
        return Ok(table.iter().filter(|e| e.pid == pid as usize).map(|e| e.handle).collect());
    }
}

fn type_name(h: HANDLE) -> Option<String> {
    let mut buf = vec![0u64; 128];
    // SAFETY: OBJECT_TYPE_INFORMATION 以 UNICODE_STRING 类型名开头，其 Buffer 指向缓冲区内。
    unsafe {
        if NtQueryObject(h, OBJECT_TYPE_INFORMATION, buf.as_mut_ptr().cast(), 1024, ptr::null_mut()) < 0 {
            return None;
        }
        let s = &*(buf.as_ptr() as *const UnicodeString);
        Some(String::from_utf16_lossy(std::slice::from_raw_parts(s.buffer, usize::from(s.length) / 2)))
    }
}

fn section_size(h: HANDLE) -> Option<u64> {
    let mut info = SectionBasic { base: ptr::null_mut(), attributes: 0, size: 0 };
    // SAFETY: 输出结构体大小如实给出。
    let st = unsafe {
        NtQuerySection(h, SECTION_BASIC_INFORMATION, (&raw mut info).cast(), size_of::<SectionBasic>(), ptr::null_mut())
    };
    (st >= 0).then_some(info.size as u64)
}

/// 整个 section 的可读写视图，进程退出前不解除（库对其中各页的 GPU 导入可比设备活得久）。
pub fn map_whole(section: &Handle, size: u64) -> io::Result<*mut u8> {
    // SAFETY: 映射整个 section；视图有意泄漏到进程结束。
    let view = unsafe { MapViewOfFile(section.0, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, size as usize) };
    if view.Value.is_null() {
        return Err(io::Error::last_os_error());
    }
    Ok(view.Value.cast())
}
