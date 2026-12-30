//! 宿主库 C API（reims-vgpu 的 reims_vgpu.h）中本程序用到的部分，布局与头文件一致。
//! 库以 raw-dylib 方式链接 reims_vgpu_c.dll：运行时 DLL 须在 PATH 中（host/step.ps1 负责）。

use std::ffi::{CStr, c_char, c_void};

pub const RVG_OK: u32 = 0;
pub const RVG_GUEST_ARCH_X86_64: u32 = 0;
/// BAR 0 中 MSI-X 表起点：库只接受此偏移以下的寄存器访问。
pub const RVG_GRAPHICS_MSIX_OFFSET: u32 = 2048;
/// reims_graphics_wire.h 的 RGFX_REG_STATUS；写 0 复位设备，会等 GPU 上已提交的工作。
pub const RGFX_REG_STATUS: u32 = 16;

pub type RaiseFn = unsafe extern "C" fn(ctx: *mut c_void, vector: u32);
pub type WindowCloseFn = unsafe extern "C" fn(ctx: *mut c_void);
pub type CursorGlyphFn = unsafe extern "C" fn(ctx: *mut c_void, display: u32, glyph: *const CursorGlyph);
pub type CursorShowFn = unsafe extern "C" fn(ctx: *mut c_void, display: u32, show: u8);
pub type CursorMoveFn = unsafe extern "C" fn(ctx: *mut c_void, display: u32);
/// 本程序不提供的回调：只占位，保持结构体布局。
pub type Unused = Option<unsafe extern "C" fn()>;

/// 没有 destroy 回调：库的线程在设备释放之后仍可能回调，`ctx` 要活到进程退出。
#[repr(C)]
pub struct GraphicsCallbacks {
    pub struct_size: u32,
    pub ctx: *mut c_void,
    pub raise_interrupt: Option<RaiseFn>,
    pub cursor_glyph: Option<CursorGlyphFn>,
    pub cursor_show: Option<CursorShowFn>,
    pub cursor_move: Option<CursorMoveFn>,
    pub route_doorbell: Unused,
    pub pool_add: Unused,
    pub pool_remove: Unused,
    pub scanout_written: Unused,
    /// 客体驱动说它在虚拟机停过之后自己校墙上时钟：只有 arm64 客体会这么报，本程序不用。
    pub guest_sets_clock: Unused,
    /// 让客体停一下（停住全部虚拟 CPU）：库把程序自己的内存导入给显卡时用，Windows 的内核在导入时会把每页第一个字节
    /// 读出来再写回去，客体在这中间写的那个字节会丢。本程序没有停住 VMware 虚拟 CPU 的办法，留空；上游说没有见过
    /// 程序因此出错，库只在日志里记一次 guest-not-held。
    pub guest_hold: Unused,
}

/// RvgDisplayCoord：像素位置或尺寸。
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct DisplayCoord {
    pub x: u16,
    pub y: u16,
}

/// RvgCursorGlyph：光标图像，只在回调期间有效；`rgba` 是 `width * 4` 字节一行的直通 alpha RGBA。
#[repr(C)]
pub struct CursorGlyph {
    pub struct_size: u32,
    pub width: u32,
    pub height: u32,
    pub hot_spot: DisplayCoord,
    pub rgba: *const u8,
    pub rgba_length: usize,
}

#[repr(C)]
pub struct WindowCallbacks {
    pub struct_size: u32,
    pub ctx: *mut c_void,
    pub pointer: Unused,
    pub key: Unused,
    pub close: Option<WindowCloseFn>,
    pub scroll: Unused,
    pub resume: Unused,
}

#[repr(C)]
pub struct WindowConfig {
    pub struct_size: u32,
    pub callbacks: *const WindowCallbacks,
    pub mode_width: u16,
    pub mode_height: u16,
    pub ratio_width: u16,
    pub ratio_height: u16,
}

#[repr(C)]
pub struct MemoryRange {
    pub physical_address: u64,
    pub physical_length: u64,
    pub host_address: *mut c_void,
}

#[repr(C)]
pub struct MemoryMap {
    pub ranges: *const MemoryRange,
    pub range_count: usize,
}

/// Windows 形式：范围背后的 section 句柄与其中偏移。
#[repr(C)]
pub struct MemoryRangeFile {
    pub handle: *mut c_void,
    pub flags: u32,
    pub offset: u64,
}

#[repr(C)]
pub struct GraphicsDeviceConfig {
    pub struct_size: u32,
    pub callbacks: *const GraphicsCallbacks,
    pub window: *const WindowConfig,
    pub memory_map: *const MemoryMap,
    pub memory_files: *const MemoryRangeFile,
    pub guest_arch: u32,
    pub display_count: u32,
    pub display_windows: *const *const WindowConfig,
    pub pool_physical_address: u64,
    pub pool_physical_length: u64,
    pub pool_host_memory: u32,
    pub headless_mode_width: u16,
    pub headless_mode_height: u16,
    pub headless_modes: *const c_void,
    pub connected_displays: u32,
    /// 宿主在客体运行前是否先载入快照：本程序不用，恒 0。它占的是 `connected_displays` 后原来的
    /// 填充，结构体大小不变，所以不带此字段编出来的宿主会把未定义的填充字节交给库。
    pub loads_snapshot: u32,
    /// 客体 CPU 是不是模拟的（QEMU 的 TCG）：VMware 上是宿主自己的 CPU，恒 0。
    pub guest_cpu_emulated: u32,
    pub region_memory: *mut c_void,
}

// 库要求 struct_size 与它编出来的一致：头文件的布局。
const _: () = assert!(size_of::<GraphicsDeviceConfig>() == 112);
const _: () = assert!(std::mem::offset_of!(GraphicsDeviceConfig, loads_snapshot) == 92);
const _: () = assert!(std::mem::offset_of!(GraphicsDeviceConfig, guest_cpu_emulated) == 96);
const _: () = assert!(std::mem::offset_of!(GraphicsDeviceConfig, region_memory) == 104);
const _: () = assert!(size_of::<GraphicsCallbacks>() == 96);
const _: () = assert!(size_of::<WindowCallbacks>() == 56);
const _: () = assert!(size_of::<CursorGlyph>() == 32);

#[repr(C)]
pub struct GraphicsDevice {
    _opaque: [u8; 0],
}

/// RvgDisplayFrame：显示器某一刻的画面，在库的内存里，交还之前库不再写它。
#[repr(C)]
pub struct DisplayFrame {
    _opaque: [u8; 0],
}

#[link(name = "reims_vgpu_c", kind = "raw-dylib")]
unsafe extern "C" {
    pub fn rvg_status_message(status: u32) -> *const c_char;
    pub fn rvg_graphics_device_create(
        config: *const GraphicsDeviceConfig,
        device: *mut *mut GraphicsDevice,
    ) -> u32;
    pub fn rvg_graphics_device_release(device: *mut GraphicsDevice);
    pub fn rvg_graphics_device_region(device: *const GraphicsDevice, size: *mut u64) -> *mut c_void;
    pub fn rvg_graphics_device_mmio_read(device: *mut GraphicsDevice, offset: u64) -> u32;
    pub fn rvg_graphics_device_mmio_write_taking(device: *mut GraphicsDevice, offset: u64, value: u32);
    pub fn rvg_graphics_device_cursor_position(device: *const GraphicsDevice, display: u32) -> DisplayCoord;
    pub fn rvg_graphics_device_display_frame_at(
        device: *mut GraphicsDevice,
        display: u32,
        count: *mut u64,
        frame: *mut *mut DisplayFrame,
        pixels: *mut *mut u8,
        width: *mut u32,
        height: *mut u32,
    ) -> u32;
    pub fn rvg_display_frame_release(frame: *mut DisplayFrame);
    pub fn rvg_graphics_device_set_headless_mode(
        device: *mut GraphicsDevice,
        display: u32,
        width: u16,
        height: u16,
    ) -> u32;
    pub fn rvg_graphics_device_set_headless_refresh(
        device: *mut GraphicsDevice,
        display: u32,
        refresh_mhz: u32,
    ) -> u32;
    pub fn rvg_quiesce_for_exit(timeout_ms: u64) -> bool;
    pub fn rvg_write_counts();
}

pub fn status_message(status: u32) -> String {
    // SAFETY: 库对任何值都返回静态的 NUL 结尾字符串。
    unsafe { CStr::from_ptr(rvg_status_message(status)) }.to_string_lossy().into_owned()
}

/// 设备句柄：库允许在任意线程调用其 rvg_graphics_device_* 函数。
#[derive(Clone, Copy)]
pub struct Device(pub *mut GraphicsDevice);
// SAFETY: 见上；释放只在所有使用者结束后由主线程进行。
unsafe impl Send for Device {}
unsafe impl Sync for Device {}

impl Device {
    pub fn mmio_read(self, offset: u32) -> u32 {
        // SAFETY: 设备在服务线程结束前不释放。
        unsafe { rvg_graphics_device_mmio_read(self.0, offset.into()) }
    }

    pub fn mmio_write(self, offset: u32, value: u32) {
        // SAFETY: 同上。
        unsafe { rvg_graphics_device_mmio_write_taking(self.0, offset.into(), value) }
    }

    /// 显示器 0（无窗口时）改为首先提供 `width` x `height`，客体在下次刷新时收到 DISPLAY_CHANGED。
    pub fn set_headless_mode(self, width: u16, height: u16) -> u32 {
        // SAFETY: 同上。
        unsafe { rvg_graphics_device_set_headless_mode(self.0, 0, width, height) }
    }

    /// 显示器 0（无窗口时）改按 `refresh_mhz`（千分之一赫兹）刷新，另列出低于它的 120 与 60 Hz。
    pub fn set_headless_refresh(self, refresh_mhz: u32) -> u32 {
        // SAFETY: 同上。
        unsafe { rvg_graphics_device_set_headless_refresh(self.0, 0, refresh_mhz) }
    }
}
