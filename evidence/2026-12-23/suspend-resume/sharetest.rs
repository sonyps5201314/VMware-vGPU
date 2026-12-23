//! 文件被映射（只剩 section 句柄和/或视图，文件句柄已关）时，再以各种方式打开它的结果。
use std::ptr;
use windows_sys::Win32::Foundation::*;
use windows_sys::Win32::Storage::FileSystem::*;
use windows_sys::Win32::System::Memory::*;

fn wide(s: &str) -> Vec<u16> { s.encode_utf16().chain([0]).collect() }

unsafe fn try_open(path: &[u16], label: &str, access: u32, share: u32, disp: u32) {
    let h = unsafe { CreateFileW(path.as_ptr(), access, share, ptr::null(), disp, FILE_ATTRIBUTE_NORMAL, ptr::null_mut()) };
    if h == INVALID_HANDLE_VALUE {
        println!("  {label}: 失败 {}", std::io::Error::last_os_error());
    } else {
        println!("  {label}: 成功");
        unsafe { CloseHandle(h) };
    }
}

fn main() {
    let dir = std::env::args().nth(1).expect("目录");
    for case in ["section+view", "view only", "section only"] {
        let path = wide(&format!("{dir}\\scratch-{}.bin", case.replace(['+', ' '], "_")));
        unsafe {
            let f = CreateFileW(path.as_ptr(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, ptr::null(), CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, ptr::null_mut());
            assert!(f != INVALID_HANDLE_VALUE);
            let s = CreateFileMappingW(f, ptr::null(), PAGE_READWRITE, 0, 1 << 20, ptr::null());
            assert!(!s.is_null());
            let v = MapViewOfFile(s, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
            assert!(!v.Value.is_null());
            CloseHandle(f);
            match case {
                "view only" => { CloseHandle(s); }
                "section only" => { UnmapViewOfFile(v); }
                _ => {}
            }
            println!("{case}（文件句柄已关）:");
            let rw = GENERIC_READ | GENERIC_WRITE;
            try_open(&path, "读写 独占 OPEN_EXISTING", rw, 0, OPEN_EXISTING);
            try_open(&path, "读写 共享读写 OPEN_EXISTING", rw, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
            try_open(&path, "读写 独占 OPEN_ALWAYS", rw, 0, OPEN_ALWAYS);
            try_open(&path, "读写 共享读写 CREATE_ALWAYS", rw, FILE_SHARE_READ | FILE_SHARE_WRITE, CREATE_ALWAYS);
            try_open(&path, "读写 共享读写 TRUNCATE_EXISTING", rw, FILE_SHARE_READ | FILE_SHARE_WRITE, TRUNCATE_EXISTING);
            try_open(&path, "读写+DELETE 共享读写 OPEN_EXISTING", rw | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
        }
    }
}
