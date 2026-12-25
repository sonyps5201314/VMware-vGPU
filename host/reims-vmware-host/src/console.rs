//! VMware 控制台视图的大小：无窗口（--headless）运行时，Reims 显示器的模式跟着它走
//! （rvg_graphics_device_set_headless_mode），如同 VMware Tools 的“自动适应客户机”。
//!
//! 客体画面在 vmware.exe 的窗口里，由 vmware-vmx 跨进程放进去的 MKSEmbedded 子窗口显示。它的父窗口
//! VMware.GuestWindow 是客体屏幕的大小；再上一层是控制台视图，客体屏幕比它大时带滚动条，外框就是
//! 客体屏幕不超出时能用满的面积。按 vmx 进程找可见的 MKSEmbedded，不会认成别的虚拟机的标签页。
//! 尺寸按每显示器 DPI 感知取，是物理像素：VMware 以一个客体像素对一个物理像素显示放得下的屏幕。

use std::ptr;
use std::sync::atomic::{AtomicBool, Ordering::Relaxed};
use std::thread;
use std::time::Duration;

use windows_sys::Win32::Foundation::{HWND, LPARAM, RECT};
use windows_sys::Win32::UI::HiDpi::{DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2, SetThreadDpiAwarenessContext};
use windows_sys::Win32::UI::WindowsAndMessaging::{
    EnumChildWindows, EnumWindows, GA_ROOT, GetAncestor, GetClassNameW, GetParent, GetWindowRect,
    GetWindowThreadProcessId, IsIconic, IsWindowVisible,
};
use windows_sys::core::BOOL;

use crate::rvg::{self, Device};
use crate::say;

/// 多久量一次视图。
const POLL: Duration = Duration::from_millis(250);
/// 连续这么多次量得一样才算拖完，才去改模式：拖动窗口边框时不跟着每一步换。
const STEADY: u32 = 2;
/// 视图再小，显示器也不小于这个（VMware 给放不下的屏幕加滚动条）。
const MIN: (u32, u32) = (1024, 640);
/// 视图再大，显示器也不大于这个：镜像区要放得下两帧（svga.rs 不发放不下的帧）。
const MAX: (u32, u32) = (5120, 2880);

/// 这台虚拟机（vmware-vmx 进程 `vmx_pid`）的控制台视图此刻的外框大小（物理像素）；找不到、
/// 不可见（别的标签页在前）或窗口最小化时为 None。
pub fn size(vmx_pid: u32) -> Option<(u32, u32)> {
    size_at(vmx_pid, &mut ptr::null_mut())
}

/// 同 [`size`]；`embedded` 是上次找到的 MKSEmbedded，它仍是这台虚拟机可见的那个就直接用，否则重找并记下。
fn size_at(vmx_pid: u32, embedded: &mut HWND) -> Option<(u32, u32)> {
    // SAFETY: 只改本线程的 DPI 感知，返回前改回。
    let old = unsafe { SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) };
    let size = view_size(vmx_pid, embedded);
    // SAFETY: 同上。
    unsafe { SetThreadDpiAwarenessContext(old) };
    size
}

/// 显示器要给的模式：视图大小限在 [MIN, MAX] 内。宽取 16 的倍数、高取偶数由库做。
pub fn fit((w, h): (u32, u32)) -> (u16, u16) {
    let side = |v: u32, lo: u32, hi: u32| v.clamp(lo, hi) as u16;
    (side(w, MIN.0, MAX.0), side(h, MIN.1, MAX.1))
}

/// 跟着控制台视图改显示器 0 的模式，直到 `stop`。`first` 是设备创建时给的视图大小。视图连续
/// STEADY 次量得一样、又和上次设的不同时才设；找不到视图时不动。
///
/// 记住找到的 MKSEmbedded，每次只验它（几个 win32k 调用）：每次都把桌面上所有顶层窗口的子窗口枚举
/// 一遍是几百次调用，进程内实测这个线程每秒约 107 次上下文切换（每 250 ms 才量一次）。
pub fn follow(device: Device, vmx_pid: u32, first: Option<(u32, u32)>, stop: &AtomicBool) {
    let mut set = first;
    let mut seen = None;
    let mut same = 0;
    let mut embedded: HWND = ptr::null_mut();
    // 库按 16 / 2 取整：视图小变时显示器可能不变，只在它真变了时才说。
    let mut shown = first.map(fit).map_or((1920, 1080), |(w, h)| rvg::offered_mode(w, h));
    while !stop.load(Relaxed) {
        thread::sleep(POLL);
        let Some(now) = size_at(vmx_pid, &mut embedded) else {
            seen = None;
            continue;
        };
        same = if seen == Some(now) { same + 1 } else { 1 };
        seen = Some(now);
        if same < STEADY || set == Some(now) {
            continue;
        }
        set = Some(now);
        let (w, h) = fit(now);
        let status = device.set_headless_mode(w, h);
        if status == rvg::RVG_OK {
            let (mw, mh) = rvg::offered_mode(w, h);
            if (mw, mh) != shown {
                say!("VMware 控制台 {}x{}：显示器改为 {mw}x{mh}", now.0, now.1);
                shown = (mw, mh);
            }
        } else {
            say!("警告：按 VMware 控制台 {}x{} 改显示器模式失败：{}", now.0, now.1, rvg::status_message(status));
        }
    }
}

fn view_size(vmx_pid: u32, embedded: &mut HWND) -> Option<(u32, u32)> {
    if embedded.is_null() || !is_view(*embedded, vmx_pid) {
        let mut search = Search { pid: vmx_pid, found: ptr::null_mut() };
        // SAFETY: 回调只在调用期间用这个指针。
        unsafe { EnumWindows(Some(top), ptr::from_mut(&mut search) as LPARAM) };
        *embedded = search.found;
        if search.found.is_null() {
            return None;
        }
    }
    // SAFETY: 句柄失效时这些调用只是失败（返回空或 0）。
    unsafe {
        let guest = GetParent(*embedded);
        let view = if guest.is_null() { guest } else { GetParent(guest) };
        if view.is_null() || IsIconic(GetAncestor(view, GA_ROOT)) != 0 {
            return None;
        }
        let mut r = RECT { left: 0, top: 0, right: 0, bottom: 0 };
        if GetWindowRect(view, &mut r) == 0 {
            return None;
        }
        let (w, h) = (r.right - r.left, r.bottom - r.top);
        (w > 0 && h > 0).then_some((w as u32, h as u32))
    }
}

struct Search {
    pid: u32,
    found: HWND,
}

unsafe extern "system" fn top(hwnd: HWND, search: LPARAM) -> BOOL {
    // SAFETY: EnumChildWindows 把同一个 search 传给 child。
    unsafe { EnumChildWindows(hwnd, Some(child), search) };
    // SAFETY: search 指向 view_size 里的 Search，枚举期间有效。
    let found = unsafe { &*(search as *const Search) }.found;
    found.is_null().into()
}

unsafe extern "system" fn child(hwnd: HWND, search: LPARAM) -> BOOL {
    // SAFETY: 同 top。
    let search = unsafe { &mut *(search as *mut Search) };
    if !is_view(hwnd, search.pid) {
        return 1;
    }
    search.found = hwnd;
    0
}

/// `hwnd` 是 vmx 进程 `vmx_pid` 的可见 MKSEmbedded（窗口已毁时各调用失败，为 false）。
fn is_view(hwnd: HWND, vmx_pid: u32) -> bool {
    let mut pid = 0;
    // SAFETY: hwnd 来自枚举或上次的结果；失效时返回 0，pid 不变。
    unsafe { GetWindowThreadProcessId(hwnd, &mut pid) };
    // SAFETY: 同上。
    pid == vmx_pid && class_is(hwnd, "MKSEmbedded") && unsafe { IsWindowVisible(hwnd) } != 0
}

fn class_is(hwnd: HWND, name: &str) -> bool {
    let mut buf = [0u16; 64];
    // SAFETY: buf 可写 64 个 u16。
    let n = unsafe { GetClassNameW(hwnd, buf.as_mut_ptr(), buf.len() as i32) };
    n > 0 && buf[..n as usize].iter().copied().eq(name.encode_utf16())
}
