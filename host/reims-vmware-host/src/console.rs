//! VMware 控制台视图的大小：无窗口（--headless）运行时，Reims 显示器的模式跟着它走
//! （rvg_graphics_device_set_headless_mode），如同 VMware Tools 的“自动适应客户机”。
//!
//! 客体画面在 vmware.exe 的窗口里，由 vmware-vmx 跨进程放进去的 MKSEmbedded 子窗口显示。它的父窗口
//! VMware.GuestWindow 是客体屏幕的大小；再上一层是控制台视图，客体屏幕比它大时带滚动条，外框就是
//! 客体屏幕不超出时能用满的面积。按 vmx 进程找可见的 MKSEmbedded，不会认成别的虚拟机的标签页。
//! 尺寸按每显示器 DPI 感知取，是物理像素：VMware 以一个客体像素对一个物理像素显示放得下的屏幕。
//!
//! 库在独显上把宽高都只取到偶数（就地绘制客体表面的统一内存设备上宽取 16 的倍数），视图的宽或高
//! 是奇数时显示器比它少一个像素：svga.rs 照 [`asked`] 把帧补齐到视图大小（重复最后一列 / 一行），
//! VMware 屏幕就和视图一样大，两边不留黑边。

use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::Relaxed};
use std::thread;
use std::time::Duration;

use windows_sys::Win32::Foundation::{HWND, LPARAM, RECT};
use windows_sys::Win32::Graphics::Gdi::{
    DEVMODEW, ENUM_CURRENT_SETTINGS, EnumDisplaySettingsW, GetMonitorInfoW, MONITOR_DEFAULTTONEAREST, MONITORINFOEXW,
    MonitorFromWindow,
};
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
/// 每量这么多次视图查一次它所在屏幕的刷新率（约 2 秒）。
const REFRESH_EVERY: u32 = 8;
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

/// 显示器要给的模式：视图大小限在 [MIN, MAX] 内。宽高取偶数（或宽取 16 的倍数）由库做。
pub fn fit((w, h): (u32, u32)) -> (u16, u16) {
    let side = |v: u32, lo: u32, hi: u32| v.clamp(lo, hi) as u16;
    (side(w, MIN.0, MAX.0), side(h, MIN.1, MAX.1))
}

/// 上次成功交给库的模式（[`fit`] 过的视图大小，库取整之前）：宽在高 16 位、高在低 16 位，0 是没设过
/// （--mode 固定、或没找到视图）。svga.rs 按它补齐帧。
static ASKED: AtomicU32 = AtomicU32::new(0);

/// 上次成功交给库的模式（库取整之前），没设过为 None。
pub fn asked() -> Option<(u32, u32)> {
    let v = ASKED.load(Relaxed);
    (v != 0).then_some((v >> 16, v & 0xffff))
}

/// 按视图大小 `view` 改显示器 0 的模式，成功则记进 [`asked`]；返回库的状态。
pub fn apply(device: Device, view: (u32, u32)) -> u32 {
    let (w, h) = fit(view);
    let status = device.set_headless_mode(w, h);
    if status == rvg::RVG_OK {
        ASKED.store(u32::from(w) << 16 | u32::from(h), Relaxed);
    }
    status
}

/// 显示器 0 现在的刷新率（Hz）；0 是没设过，库按 60 Hz。svga.rs 按它定取帧间隔。
static REFRESH_HZ: AtomicU32 = AtomicU32::new(0);

/// 显示器 0 现在的刷新率（Hz）。
pub fn refresh_hz() -> u32 {
    match REFRESH_HZ.load(Relaxed) {
        0 => 60,
        hz => hz,
    }
}

/// 这台虚拟机的控制台所在屏幕的刷新率（Hz）；找不到视图或 Windows 不说（0、1 是“硬件缺省”）时为 None。
pub fn screen_hz(vmx_pid: u32) -> Option<u32> {
    let mut embedded = ptr::null_mut();
    size_at(vmx_pid, &mut embedded)?;
    screen_hz_of(embedded)
}

fn screen_hz_of(hwnd: HWND) -> Option<u32> {
    // SAFETY: 两个结构都是纯数据，全 0 合法；各自的 size 字段在调用前填好，句柄失效时调用只是失败。
    unsafe {
        let mut info: MONITORINFOEXW = std::mem::zeroed();
        info.monitorInfo.cbSize = size_of::<MONITORINFOEXW>() as u32;
        let monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if GetMonitorInfoW(monitor, ptr::from_mut(&mut info).cast()) == 0 {
            return None;
        }
        let mut mode: DEVMODEW = std::mem::zeroed();
        mode.dmSize = size_of::<DEVMODEW>() as u16;
        if EnumDisplaySettingsW(info.szDevice.as_ptr(), ENUM_CURRENT_SETTINGS, &mut mode) == 0 {
            return None;
        }
        (mode.dmDisplayFrequency > 1).then_some(mode.dmDisplayFrequency)
    }
}

/// 显示器 0 最高的刷新率（Hz）。再高 VMware 的窗口也画不出来：12-30 在 240 Hz 的屏幕上量窗口实际上屏，
/// 客体每秒画 60、120、240 帧时分别约 60、95、96 帧（evidence/2026-12-30/refresh-rate），多画的白费 CPU 和 GPU。
const MAX_HZ: u32 = 120;

/// 按控制台所在屏幕的刷新率 `screen` 定显示器 0 的（不低于 60、不高于 [`MAX_HZ`]）；没变就不动。
pub fn apply_refresh(device: Device, screen: u32) {
    let hz = screen.clamp(60, MAX_HZ);
    if hz == refresh_hz() {
        return;
    }
    let status = device.set_headless_refresh(hz * 1000);
    if status == rvg::RVG_OK {
        REFRESH_HZ.store(hz, Relaxed);
        say!("VMware 控制台所在的屏幕是 {screen} Hz：显示器按 {hz} Hz 刷新");
    } else {
        say!("警告：把显示器的刷新率改成 {hz} Hz 失败：{}", rvg::status_message(status));
    }
}

/// 新设备从库的 60 Hz 起步：忘掉上一台设备的刷新率。
pub fn forget_refresh() {
    REFRESH_HZ.store(0, Relaxed);
}

/// 跟着控制台视图改显示器 0 的模式，直到 `stop`。`first` 是设备创建后已按它设过（[`apply`]）的视图
/// 大小。视图连续 STEADY 次量得一样、又和上次设的不同时才设；找不到视图时不动。
///
/// 记住找到的 MKSEmbedded，每次只验它（几个 win32k 调用）：每次都把桌面上所有顶层窗口的子窗口枚举
/// 一遍是几百次调用，进程内实测这个线程每秒约 107 次上下文切换（每 250 ms 才量一次）。
pub fn follow(device: Device, vmx_pid: u32, first: Option<(u32, u32)>, stop: &AtomicBool) {
    let mut set = first;
    let mut seen = None;
    let mut same = 0;
    let mut embedded: HWND = ptr::null_mut();
    let mut round = 0u32;
    while !stop.load(Relaxed) {
        thread::sleep(POLL);
        let Some(now) = size_at(vmx_pid, &mut embedded) else {
            seen = None;
            continue;
        };
        round = round.wrapping_add(1);
        if round.is_multiple_of(REFRESH_EVERY)
            && let Some(hz) = screen_hz_of(embedded)
        {
            apply_refresh(device, hz);
        }
        same = if seen == Some(now) { same + 1 } else { 1 };
        seen = Some(now);
        if same < STEADY || set == Some(now) {
            continue;
        }
        set = Some(now);
        // 实际的模式 svga.rs 换尺寸时会说（“SVGA：显示器 …”）。
        let status = apply(device, now);
        if status == rvg::RVG_OK {
            say!("VMware 控制台 {}x{}：显示器按它改", now.0, now.1);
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
