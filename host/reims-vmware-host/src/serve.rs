//! 服务循环：独立进程与进程内共用的 run()，以及独立进程的命令行入口 main_cli()。
//!
//! [`Backend`] 分两种落法。[`Backend::Remote`]（独立进程，main.rs）隔进程边界：复制 vmx 的客体 RAM
//! section 映射进来，客体 doorbell 走信箱槽轮询。[`Backend::InProcess`]（reims_vmx.dll 注入 vmx 后由
//! inproc.rs 调起）客体内存就在本进程里，客体 doorbell 走 VMware backdoor 裸命令同步进来（vmx.rs 登记
//! 到 vmx 命令表），宿主回中断借 SVGA 中断线真发 MSI。两者都仍维护信箱页：backdoor/MSI 不可用时退回
//! 槽轮询，作兜底。

use std::ffi::c_void;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::sync::{Mutex, OnceLock};
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::*};
use std::time::{Duration, Instant};
use std::{io, ptr, thread};

use windows_sys::Win32::Foundation::{WAIT_ABANDONED, WAIT_OBJECT_0};
use windows_sys::Win32::Media::timeBeginPeriod;
use windows_sys::Win32::System::Console::SetConsoleCtrlHandler;
use windows_sys::Win32::System::Threading::{
    CreateMutexW, GetCurrentProcess, TerminateProcess, WaitForSingleObject,
};
use windows_sys::core::BOOL;

use crate::guest_ram::GIB;
use crate::mailbox::{IRQS, PAGE, Page, READS, WRITES};
use crate::{console, gpu, guest_ram, mailbox, rvg, say, svga, throttle, vmx};

const DEFAULT_VMX: &str = r"F:\Virtual Machines\VMware-vGPU-Tahoe26\VMware-vGPU-Tahoe26.vmx";
/// guest/vmware-pci/Info.plist 的 ReimsBar0、ReimsBar2、ReimsBar2Length，两边须一致；OpenCore
/// 预留 [BAR0_PHYS, BAR2_PHYS + BAR2_LENGTH)。
const BAR0_PHYS: u64 = 0x1_FFE0_0000;
const BAR2_PHYS: u64 = 0x2_0000_0000;
const BAR2_LENGTH: u64 = GIB;

pub static STOP: AtomicBool = AtomicBool::new(false);
/// vmware-vmx 已退出（虚拟机关机）：进程以 EXIT_VM_GONE 结束，常驻的父进程据此等下一次开机。
pub static VM_GONE: AtomicBool = AtomicBool::new(false);
pub const EXIT_VM_GONE: u8 = 10;
/// 这台虚拟机服务不了（.vmx 读不出 memsize、BAR 不在客体 RAM 中）：重试也没用，常驻的父进程随之结束。
pub const EXIT_UNSERVABLE: u8 = 11;
/// 出现即停止（相对工作目录，桌面启动器把它设为项目根）：供脚本干净地停下宿主。
const STOP_FILE: &str = r"artifacts\reims-vmware-host.stop";
/// 出现即把其中的数作为新的 SPIN_US，读后删掉。
const SPIN_FILE: &str = r"artifacts\reims-vmware-host.spin";
/// Args::spin_us 取这个值即自动定（mailbox::SPIN_AUTO）：进程内没给 --spin-us 时（host_spawn.h 的 SpinUs）。
pub const SPIN_AUTO: u32 = u32::MAX;

/// 上面两个控制文件相对的目录。独立进程宿主不设：它的工作目录就是（vmx-host.cfg 的 dir=，或桌面启动器设的
/// 项目根）。进程内的工作目录是 vmx 的（虚拟机目录），由 reims_vmx_start 给出 cfg 的 dir= 设在这里。
static CONTROL_DIR: OnceLock<PathBuf> = OnceLock::new();

/// 服务线程收尾走到了哪一步：进程内的 exit 钩子等静默超时时报出它，好知道卡在哪。
static STAGE: Mutex<&str> = Mutex::new("未开始");

/// 记下服务线程走到的一步（见 [`STAGE`]）。
pub fn stage(at: &'static str) {
    *STAGE.lock().unwrap_or_else(|e| e.into_inner()) = at;
}

/// 服务线程最近走到的一步。
pub fn current_stage() -> &'static str {
    *STAGE.lock().unwrap_or_else(|e| e.into_inner())
}

/// 控制文件的路径（见 [`CONTROL_DIR`]）。
fn control(file: &str) -> PathBuf {
    match CONTROL_DIR.get() {
        Some(dir) => dir.join(file),
        None => PathBuf::from(file),
    }
}

/// 落法：独立进程 vs 进程内（见模块文档）。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Backend {
    Remote,
    InProcess,
}

pub struct Args {
    /// 常驻：等虚拟机开机，每次开机起子进程服务它（supervise）。
    stay: bool,
    vmx: PathBuf,
    /// 服务这个 vmware-vmx 进程（`--vmx-pid`）；None 即按 `vmx` 的命令行找。
    vmx_pid: Option<u32>,
    window: bool,
    ram_map: bool,
    spin_us: u32,
    timers: bool,
    /// 无窗口时固定的模式；None 即跟着 VMware 控制台视图。
    mode: Option<(u16, u16)>,
    /// 独立进程恒 Remote；inproc.rs 用 [`Args::inprocess`] 建 InProcess。
    backend: Backend,
    /// 控制文件相对的目录（见 [`CONTROL_DIR`]）；None 即工作目录。
    control_dir: Option<PathBuf>,
}

impl Args {
    /// 进程内服务的参数：pid 即本进程，无窗口（画面只走 SVGA 镜像），走 backdoor/MSI；控制文件放
    /// `control_dir` 下（vmx 的工作目录是虚拟机目录，不能用相对路径）。
    pub fn inprocess(vmx: PathBuf, control_dir: Option<PathBuf>, spin_us: u32) -> Self {
        Self {
            stay: false,
            vmx,
            vmx_pid: Some(std::process::id()),
            window: false,
            ram_map: true,
            spin_us,
            timers: true,
            mode: None,
            backend: Backend::InProcess,
            control_dir,
        }
    }
}

fn args() -> Result<Args, String> {
    let mut a = Args {
        stay: false,
        vmx: DEFAULT_VMX.into(),
        vmx_pid: None,
        window: true,
        ram_map: true,
        spin_us: mailbox::SPIN_US.load(Relaxed),
        timers: true,
        mode: None,
        backend: Backend::Remote,
        control_dir: None,
    };
    let mut it = std::env::args().skip(1);
    while let Some(arg) = it.next() {
        match arg.as_str() {
            "--stay" => a.stay = true,
            "--vmx" => a.vmx = it.next().ok_or("--vmx 缺路径")?.into(),
            "--vmx-pid" => a.vmx_pid = Some(it.next().and_then(|v| v.parse().ok()).ok_or("--vmx-pid 缺进程号")?),
            "--headless" => a.window = false,
            "--no-ram-map" => a.ram_map = false,
            "--timer-throttle" => a.timers = false,
            "--spin-us" => {
                a.spin_us = it.next().and_then(|v| v.parse().ok()).ok_or("--spin-us 缺微秒数")?;
            }
            "--mode" => {
                let mode = it.next().and_then(|v| {
                    let (w, h) = v.split_once(['x', 'X'])?;
                    Some((w.parse().ok()?, h.parse().ok()?))
                });
                a.mode = Some(mode.ok_or("--mode 要 WxH，如 2560x1440")?);
            }
            _ => {
                return Err(format!(
                    "未知参数 {arg}；用法：[--stay] [--vmx <path>] [--vmx-pid <pid>] [--headless [--mode WxH]] [--no-ram-map] [--spin-us <n>] [--timer-throttle]"
                ));
            }
        }
    }
    if a.mode.is_some() && a.window {
        return Err("--mode 只用于 --headless：有窗口时显示器的模式是窗口的大小".into());
    }
    Ok(a)
}

unsafe extern "C" fn raise_interrupt(ctx: *mut c_void, vector: u32) {
    // SAFETY: ctx 是信箱页的待处理中断字，进程结束前一直映射。
    let pending = unsafe { &*(ctx as *const AtomicU32) };
    if pending.fetch_or(1 << (vector & 31), SeqCst) == 0 {
        mailbox::raised();
    }
    // 进程内且 SVGA 中断线已就位时，借它真发一次 MSI（客体 ISR 立刻取走）；否则 no-op，客体轮询。
    vmx::pulse();
    IRQS.fetch_add(1, Relaxed);
}

unsafe extern "C" fn window_closed(_: *mut c_void) {
    say!("窗口已关闭：停止");
    STOP.store(true, Relaxed);
}

unsafe extern "system" fn console_ctrl(_: u32) -> BOOL {
    STOP.store(true, Relaxed);
    1
}

/// RAM 各段去掉 [start, end) 后的 (物理地址, 长度, section 偏移)。
fn ram_without(memsize: u64, start: u64, end: u64) -> Vec<(u64, u64, u64)> {
    let mut out = Vec::new();
    for (p, l, off) in guest_ram::ram_ranges(memsize) {
        if p < start {
            let len = l.min(start - p);
            out.push((p, len, off));
        }
        if p + l > end {
            let from = p.max(end);
            out.push((from, p + l - from, off + (from - p)));
        }
    }
    out
}

pub fn run(a: Args) -> io::Result<bool> {
    // 这几步出错是这台虚拟机本身服务不了（Unsupported → EXIT_UNSERVABLE），重试无用。
    let memsize = guest_ram::memsize(&a.vmx)
        .map_err(|e| io::Error::new(io::ErrorKind::Unsupported, format!("{}：{e}", a.vmx.display())))?;
    let place = |phys, len| {
        guest_ram::section_offset(memsize, phys, len).ok_or_else(|| {
            io::Error::new(io::ErrorKind::Unsupported, format!("{phys:#x}+{len:#x} 不在 {memsize:#x} 字节客体 RAM 中"))
        })
    };
    let bar0_at = place(BAR0_PHYS, PAGE)?;
    let bar2_at = place(BAR2_PHYS, BAR2_LENGTH)?;
    let mirror_at = place(svga::MIRROR_PHYS, svga::MIRROR_LENGTH)?;
    let (pid, process) = match a.vmx_pid {
        Some(pid) => (pid, guest_ram::open_vmx(pid, &a.vmx)?),
        None => guest_ram::vmx_process(&a.vmx)?,
    };
    // 进程退出前一直持有：同一 vmx 的别的宿主在这期间只等着。
    let Some(_serving) = claim_vmx(pid, &process) else {
        return Ok(true);
    };
    let Some(section) = ram_section(&a, pid, &process, memsize)? else {
        return Ok(true);
    };
    let view = guest_ram::map_whole(&section, memsize)?;
    say!("vmx {pid}，客体 RAM {} GiB；BAR0 {BAR0_PHYS:#x}（section {bar0_at:#x}），BAR2 {BAR2_PHYS:#x}（section {bar2_at:#x}）", memsize / GIB);

    // 库按页导入客体 RAM 时不碰 BAR 所在的预留区。
    let ram = ram_without(memsize, BAR0_PHYS, BAR2_PHYS + BAR2_LENGTH);
    let ranges: Vec<rvg::MemoryRange> = ram
        .iter()
        // SAFETY: 偏移都在整个 section 的视图内。
        .map(|&(p, l, off)| rvg::MemoryRange {
            physical_address: p,
            physical_length: l,
            host_address: unsafe { view.add(off as usize) }.cast(),
        })
        .collect();
    let files: Vec<rvg::MemoryRangeFile> =
        ram.iter().map(|&(_, _, off)| rvg::MemoryRangeFile { handle: section.0, flags: 0, offset: off }).collect();
    let map = rvg::MemoryMap { ranges: ranges.as_ptr(), range_count: ranges.len() };
    for &(p, l, off) in &ram {
        say!("  RAM {p:#011x} +{l:#011x} ← section {off:#011x}");
    }

    // SAFETY: BAR0 偏移页对齐，在视图内。
    let page = unsafe { Page::new(view.add(bar0_at as usize)) };
    // SAFETY: 镜像区页对齐，其后 MIRROR_LENGTH 字节在视图内。
    let mirror = unsafe { svga::Mirror::new(view.add(mirror_at as usize)) };
    let callbacks = rvg::GraphicsCallbacks {
        struct_size: size_of::<rvg::GraphicsCallbacks>() as u32,
        ctx: ptr::from_ref(page.pending()).cast_mut().cast(),
        raise_interrupt: Some(raise_interrupt),
        // 光标交给 svga.rs：VMware 窗口里由客体的 SVGA 驱动显示。
        cursor_glyph: Some(svga::cursor_glyph),
        cursor_show: Some(svga::cursor_show),
        cursor_move: Some(svga::cursor_move),
        route_doorbell: None,
        pool_add: None,
        pool_remove: None,
        scanout_written: None,
        guest_sets_clock: None,
        guest_hold: None,
    };
    let window_callbacks = rvg::WindowCallbacks {
        struct_size: size_of::<rvg::WindowCallbacks>() as u32,
        ctx: ptr::null_mut(),
        pointer: None,
        key: None,
        close: Some(window_closed),
        scroll: None,
        resume: None,
    };
    let window = rvg::WindowConfig {
        struct_size: size_of::<rvg::WindowConfig>() as u32,
        callbacks: &window_callbacks,
        mode_width: 0,
        mode_height: 0,
        ratio_width: 0,
        ratio_height: 0,
    };
    let mut config = rvg::GraphicsDeviceConfig {
        struct_size: size_of::<rvg::GraphicsDeviceConfig>() as u32,
        callbacks: &callbacks,
        window: if a.window { &window } else { ptr::null() },
        memory_map: if a.ram_map { &map } else { ptr::null() },
        memory_files: if a.ram_map { files.as_ptr() } else { ptr::null() },
        guest_arch: rvg::RVG_GUEST_ARCH_X86_64,
        display_count: 1,
        display_windows: ptr::null(),
        pool_physical_address: 0,
        pool_physical_length: 0,
        pool_host_memory: 0,
        headless_mode_width: 0,
        headless_mode_height: 0,
        headless_modes: ptr::null(),
        connected_displays: 0,
        loads_snapshot: 0,
        guest_cpu_emulated: 0,
        // SAFETY: BAR2 偏移页对齐，其后 BAR2_LENGTH 字节在视图内。
        region_memory: unsafe { view.add(bar2_at as usize) }.cast(),
    };

    // SAFETY: 处理函数只置一个原子标志。
    unsafe { SetConsoleCtrlHandler(Some(console_ctrl), 1) };
    if let Some(dir) = &a.control_dir {
        let _ = CONTROL_DIR.set(dir.clone());
    }
    if a.spin_us == SPIN_AUTO {
        mailbox::SPIN_AUTO.store(true, Relaxed);
        mailbox::SPIN_US.store(mailbox::SPIN_DEFAULT, Relaxed);
        say!(
            "客体取走中断后自旋：宿主借到 SVGA 的 MSI 前 {} us、借到后 0（运行中写 {} 可固定）",
            mailbox::SPIN_DEFAULT,
            control(SPIN_FILE).display()
        );
    } else {
        mailbox::SPIN_US.store(a.spin_us, Relaxed);
        say!("客体取走中断后自旋 {} us 再睡（--spin-us；运行中写 {} 可改）", a.spin_us, control(SPIN_FILE).display());
    }
    // vmx 的电源节流两种模式都由 watch 每 5 s 查、被改回就重设（throttle.rs）：vmx 自己只关了执行速度
    // 节流，没窗口时 Windows 会忽略它替客体要的计时器分辨率，客体的计时器与镜像线程的等待都按 15.6 ms
    // 的滴答走（进程内实测：没人碰这台虚拟机的窗口时，镜像线程 1 ms 的小睡睡 15 ms、客体送完一帧要
    // 33 ms，窗口里只剩约 20 帧/秒）。进程内本进程就是 vmx，解的就是它自己。
    // 进程内不调 timeBeginPeriod：vmx 把别的"第三方时钟频率"视为致命（已中和，见 vmx.rs 的
    // defuse_clock_guard），分辨率由 vmx 自己设。独立进程没有窗口，自己也要解节流、设 1 ms。
    let remote = a.backend == Backend::Remote;
    let vmx_proc = throttle::Process::open(pid)
        .inspect_err(|e| say!("警告：打不开 vmx 设电源节流（{e}）：客体计时器可能只有 15.6 ms 精度"))
        .ok();
    if remote {
        // 宿主自己也没有窗口：先解了忽略计时器分辨率的节流，1 ms 的分辨率才算数（throttle.rs）。
        if let Err(e) = throttle::Process::open(std::process::id()).and_then(|p| p.unthrottle(true)) {
            say!("警告：设本进程电源节流失败（{e}）：镜像线程的等待可能只有 15.6 ms 精度");
        }
        // SAFETY: 普通 winmm 调用；进程结束时随之撤销。
        unsafe { timeBeginPeriod(1) };
    } else {
        say!("进程内：定时器分辨率由 vmx 自己设（不调 timeBeginPeriod），本进程（vmx）的电源节流照样每 5 s 解");
    }
    // 无窗口且没给 --mode 时，显示器跟着 VMware 控制台视图的大小（console.rs）。
    let follow_console = !a.window && a.mode.is_none();
    match (a.window, a.mode) {
        (true, _) => {}
        (false, Some((w, h))) => say!("无窗口：显示器固定 {w}x{h}（--mode）"),
        (false, None) => say!("无窗口：显示器跟着 VMware 控制台视图的大小"),
    }
    // 用户在「显卡切换」里选的 GPU：每次建设备前读一次（gpu.rs），服务结束时删掉本虚拟机的记录。
    let mut gpu = gpu::Running::new(&a.vmx, pid);
    thread::scope(|s| {
        s.spawn(|| watch(&process, vmx_proc.as_ref(), a.timers));
        // 每次启动一台设备：BAR 所在的 RAM 由客体固件在该次启动预留之后才是设备的，此前只读
        // 客体内存；客体撤掉设备之后，等它重启才开新纪元（mailbox.rs）。
        while {
            stage("等客体 nub 心跳（wait_for_guest）");
            page.wait_for_guest(&STOP)
        } {
            say!("客体 nub 心跳已见：BAR 的 RAM 已预留");
            match page.take_over(&STOP) {
                mailbox::TakeOver::Ready => {}
                mailbox::TakeOver::GuestRestarted => {
                    say!("客体已重启：等新一次启动的心跳");
                    continue;
                }
                mailbox::TakeOver::Stopped => break,
            }
            // 显示器从控制台视图此刻的大小起步（找不到时库给 1920x1080），--mode 则固定为它。
            let first = if follow_console { console::size(pid) } else { None };
            let (w, h) = a.mode.or(first.map(console::fit)).unwrap_or((0, 0));
            config.headless_mode_width = w;
            config.headless_mode_height = h;
            if follow_console {
                match first {
                    Some((w, h)) => say!("VMware 控制台 {w}x{h}：显示器从它起步"),
                    None => say!("没找到 VMware 控制台视图（不可见或最小化）：显示器从缺省模式起步"),
                }
            }
            if !remote {
                // NVIDIA 驱动初始化会调 timeBeginPeriod，不先中和 vmx 的包装，vmx 就 PANIC。
                vmx::defuse_clock_guard();
            }
            gpu.apply();
            let started = Instant::now();
            let mut handle = ptr::null_mut();
            // SAFETY: config 及其指向的表在调用期间有效（且活到设备释放之后）。
            let status = unsafe { rvg::rvg_graphics_device_create(&config, &mut handle) };
            if status != rvg::RVG_OK {
                return Err(io::Error::other(format!("rvg_graphics_device_create: {}", rvg::status_message(status))));
            }
            let mut size = 0u64;
            // SAFETY: 设备刚创建。
            let region = unsafe { rvg::rvg_graphics_device_region(handle, &mut size) };
            say!("设备已创建（{:.3} s）：region {size:#x} 字节", started.elapsed().as_secs_f64());
            if region.cast::<u8>() != config.region_memory.cast::<u8>() || size > BAR2_LENGTH {
                // SAFETY: 设备未被其他线程使用。
                unsafe { rvg::rvg_graphics_device_release(handle) };
                return Err(io::Error::other("region 不在 BAR2 中"));
            }
            let device = rvg::Device(handle);
            // 配置里的起步模式按上游的取法（宽取 16 的倍数）；开放信箱页、客体问模式之前按钩子的取法
            // （独显上只取偶数）再设一次，开机就和视图一样宽。
            if let Some(view) = first {
                let status = console::apply(device, view);
                if status != rvg::RVG_OK {
                    say!("警告：按 VMware 控制台 {}x{} 设显示器模式失败：{}", view.0, view.1, rvg::status_message(status));
                }
            }
            console::forget_refresh();
            if follow_console && let Some(hz) = console::screen_hz(pid) {
                console::apply_refresh(device, hz);
            }
            let epoch = page.open();
            say!("信箱页已开放（纪元 {epoch}）：等客体 nub 发布设备；Ctrl+C 或关窗口停止");
            // 进程内：把这台设备登记到 backdoor 快路径（客体 doorbell 同步进来），并让 raise_interrupt
            // 借 SVGA 中断线真发 MSI。服务结束前撤销。Remote 下均为 no-op。
            let backdoor = (a.backend == Backend::InProcess).then(|| vmx::install(device, page));
            // 镜像线程（读回显示器）与跟随线程（改它的模式）只在设备活着时用它：服务结束即叫停，
            // 等它们退出再释放设备。
            let device_stop = AtomicBool::new(false);
            let ended = thread::scope(|s| {
                let halt = &device_stop;
                s.spawn(move || svga::mirror(page, mirror, device, halt));
                if follow_console {
                    s.spawn(move || console::follow(device, pid, first, halt));
                }
                stage("服务中（mailbox::serve）");
                let ended = mailbox::serve(page, device, epoch, &STOP);
                stage("等镜像/跟随线程退出");
                device_stop.store(true, Relaxed);
                ended
            });
            // backdoor 快路径先撤（此后客体的 doorbell 退回信箱槽），再释放设备。
            stage("撤 backdoor");
            drop(backdoor);
            stage("释放设备（rvg_graphics_device_release）");
            // SAFETY: 服务线程已结束，设备不再被使用。
            unsafe {
                rvg::rvg_write_counts();
                rvg::rvg_graphics_device_release(handle);
            }
            match ended {
                mailbox::Ended::Stopped => {
                    say!("信箱页已撤下；设备已释放");
                    break;
                }
                mailbox::Ended::GuestRestarted => say!("客体重启：设备已释放，等新一次启动的心跳"),
                mailbox::Ended::GuestWithdrew => say!("客体撤掉了纪元 {epoch} 的设备：已释放"),
                mailbox::Ended::GuestLate => say!("客体不发布纪元 {epoch} 的设备（它的 WindowServer 已起来）：已释放"),
            }
        }
        STOP.store(true, Relaxed);
        Ok(())
    })?;
    let started = Instant::now();
    // SAFETY: 所有设备已释放，库的调用都已返回。
    stage("库静默（rvg_quiesce_for_exit）");
    let quiet = unsafe { rvg::rvg_quiesce_for_exit(10_000) };
    stage("已返回");
    say!("库静默{}：{:.2} s", if quiet { "完" } else { "超时" }, started.elapsed().as_secs_f64());
    Ok(quiet)
}

/// 同一个 vmx 只许一个宿主服务：桌面启动器的常驻宿主（`--stay`）和映像劫持启动器起的宿主可能同时在，
/// 两个都去接手信箱页就会互相撤下对方的魔数。按 vmx 进程号的命名互斥体，拿到了才碰客体内存，进程退出时
/// 随之放开（线程结束即弃置）。拿不到（被占，或对方以管理员建的、本进程打不开）就等：对方结束后客体的设备
/// 已撤下，take_over 会等客体重启。其间 vmx 退出（置 VM_GONE）或叫停返回 None。
fn claim_vmx(pid: u32, process: &guest_ram::Handle) -> Option<guest_ram::Handle> {
    let name: Vec<u16> = format!("Local\\reims-vmware-host-vmx-{pid}").encode_utf16().chain(Some(0)).collect();
    let mut told = false;
    loop {
        // SAFETY: 名字以 0 结尾；失败返回 NULL。
        let h = unsafe { CreateMutexW(ptr::null(), 0, name.as_ptr()) };
        if !h.is_null() {
            let h = guest_ram::Handle(h);
            // SAFETY: 互斥体句柄有效。
            if matches!(unsafe { WaitForSingleObject(h.0, 0) }, WAIT_OBJECT_0 | WAIT_ABANDONED) {
                if told {
                    say!("另一个宿主已结束：接手 vmx {pid}");
                }
                return Some(h);
            }
        }
        if !told {
            say!("另一个宿主正在服务 vmx {pid}：等它结束");
            told = true;
        }
        // SAFETY: 进程句柄带 SYNCHRONIZE。
        if unsafe { WaitForSingleObject(process.0, 0) } == WAIT_OBJECT_0 {
            say!("vmware-vmx 已退出");
            VM_GONE.store(true, Relaxed);
            return None;
        }
        if !nap(Duration::from_millis(250)) {
            return None;
        }
    }
}

/// vmx 的客体 RAM section。按进程号服务（`--vmx-pid`：启动器在 vmx 刚起来时就起宿主）时 vmx 可能还没
/// 建好客体 RAM，就等它建好；其间 vmx 退出（置 VM_GONE）或叫停返回 None。按命令行找时照旧直接报错。
fn ram_section(a: &Args, pid: u32, process: &guest_ram::Handle, memsize: u64) -> io::Result<Option<guest_ram::Handle>> {
    let mut told = false;
    loop {
        match guest_ram::guest_ram_section(pid, process, memsize) {
            Ok(section) => return Ok(Some(section)),
            Err(e) if a.vmx_pid.is_some() => {
                if !told {
                    say!("等 vmx {pid} 建好客体 RAM（{e}）");
                    told = true;
                }
            }
            Err(e) => return Err(e),
        }
        // SAFETY: 进程句柄带 SYNCHRONIZE。
        if unsafe { WaitForSingleObject(process.0, 0) } == WAIT_OBJECT_0 {
            say!("vmware-vmx 在建好客体 RAM 之前就退出了");
            VM_GONE.store(true, Relaxed);
            return Ok(None);
        }
        if !nap(Duration::from_millis(250)) {
            return Ok(None);
        }
    }
}

/// vmware-vmx 退出或停止文件出现即停止；访问计数有变时每 5 s 报一次；vmx 的电源节流每 5 s 查一次，
/// 被改回就重设（throttle.rs）。STOP 后返回。
fn watch(process: &guest_ram::Handle, vmx_proc: Option<&throttle::Process>, timers: bool) {
    let mut told = (0u64, 0, 0, 0, 0);
    let mut last_tell = Instant::now();
    let mut last_check: Option<Instant> = None;
    while !STOP.load(Relaxed) {
        if let Some(vmx_proc) = vmx_proc
            && last_check.is_none_or(|t| t.elapsed() >= Duration::from_secs(5))
        {
            match vmx_proc.unthrottle(timers) {
                Ok(Some((control, state))) => say!(
                    "vmx 电源节流 control {control:#x} state {state:#x} → 不节流执行速度、{}计时器分辨率",
                    if timers { "不忽略" } else { "忽略（--timer-throttle）" }
                ),
                Ok(None) => {}
                Err(e) => say!("警告：设 vmx 电源节流失败：{e}"),
            }
            last_check = Some(Instant::now());
        }
        // SAFETY: 进程句柄带 SYNCHRONIZE。
        if unsafe { WaitForSingleObject(process.0, 250) } == WAIT_OBJECT_0 {
            say!("vmware-vmx 已退出：停止");
            VM_GONE.store(true, Relaxed);
            STOP.store(true, Relaxed);
            break;
        }
        if std::fs::remove_file(control(STOP_FILE)).is_ok() {
            say!("见到 {}：停止", control(STOP_FILE).display());
            STOP.store(true, Relaxed);
            break;
        }
        if let Ok(text) = std::fs::read_to_string(control(SPIN_FILE)) {
            let _ = std::fs::remove_file(control(SPIN_FILE));
            match text.trim().parse::<u32>() {
                Ok(us) => {
                    mailbox::SPIN_AUTO.store(false, Relaxed);
                    mailbox::SPIN_US.store(us, Relaxed);
                    say!("客体取走中断后改为自旋 {us} us");
                }
                Err(_) => say!("{} 里不是微秒数：{:?}", control(SPIN_FILE).display(), text.trim()),
            }
        }
        let bd = (vmx::BDOOR_READS.load(Relaxed), vmx::BDOOR_WRITES.load(Relaxed));
        let now = (READS.load(Relaxed), WRITES.load(Relaxed), IRQS.load(Relaxed), bd.0, bd.1);
        if now != told && last_tell.elapsed() >= Duration::from_secs(5) {
            if bd.0 + bd.1 > 0 {
                say!("访问：读 {} 写 {}，中断 {}；backdoor 读 {} 写 {}", now.0, now.1, now.2, bd.0, bd.1);
            } else {
                say!("访问：读 {} 写 {}，中断 {}", now.0, now.1, now.2);
            }
            if let Some(line) = mailbox::take_times() {
                say!("{line}");
            }
            if let Some(line) = vmx::take_serve_times() {
                say!("{line}");
            }
            told = now;
            last_tell = Instant::now();
        }
    }
}

/// 睡 `d`，其间见到 STOP 或停止文件即返回 false。
fn nap(d: Duration) -> bool {
    let until = Instant::now() + d;
    while Instant::now() < until {
        if STOP.load(Relaxed) || std::fs::remove_file(control(STOP_FILE)).is_ok() {
            return false;
        }
        thread::sleep(Duration::from_millis(250));
    }
    true
}

/// `--stay`：等虚拟机开机（运行 `--vmx` 的 vmware-vmx 出现），起一个不带 `--stay` 的子进程服务
/// 这次开机，等它结束。子进程成功结束是用户叫停（停止文件、Ctrl+C），常驻随之结束；虚拟机关机
/// （EXIT_VM_GONE）或子进程出错，vmx 还在就 5 s 后再起（开机之初 vmx 还没建好客体 RAM 时会出错），
/// 不在就等下一次开机。库与客体 RAM 的映射都在子进程里，随它退出放掉：库要求 memory map 的内存
/// 一直映射到进程退出（GPU 对其中各页的导入可比设备活得久），同一进程里不能为下一次开机重新映射。
fn supervise(a: &Args) -> ExitCode {
    // SAFETY: 处理函数只置一个原子标志；Ctrl+C 同时送到子进程，由它自己停下。
    unsafe { SetConsoleCtrlHandler(Some(console_ctrl), 1) };
    let exe = match std::env::current_exe() {
        Ok(exe) => exe,
        Err(e) => {
            say!("失败：找不到本程序的路径：{e}");
            return ExitCode::FAILURE;
        }
    };
    let child_args: Vec<String> = std::env::args().skip(1).filter(|s| s != "--stay").collect();
    if let Some(pid) = a.vmx_pid {
        return follow(&exe, &child_args, pid, &a.vmx);
    }
    say!("常驻：等 {} 开机；Ctrl+C 或建 {STOP_FILE} 停止", a.vmx.display());
    loop {
        let mut told = 0;
        loop {
            let n = guest_ram::vmx_count(&a.vmx).unwrap_or_else(|e| {
                say!("常驻：查 vmware-vmx.exe 失败：{e}");
                0
            });
            if n == 1 {
                break;
            }
            if n > 1 && n != told {
                say!("常驻：运行 {} 的 vmware-vmx.exe 有 {n} 个，应为 1", a.vmx.display());
            }
            told = n;
            if !nap(Duration::from_secs(1)) {
                say!("常驻：停止");
                return ExitCode::SUCCESS;
            }
        }
        say!("常驻：虚拟机已开机，起子进程服务它");
        let status = match std::process::Command::new(&exe).args(&child_args).status() {
            Ok(status) => status,
            Err(e) => {
                say!("失败：起子进程：{e}");
                return ExitCode::FAILURE;
            }
        };
        match status.code() {
            Some(0) => {
                say!("常驻：子进程按要求停止，常驻随之停止");
                return ExitCode::SUCCESS;
            }
            Some(code) if code == i32::from(EXIT_VM_GONE) => say!("常驻：虚拟机已关机，等它下次开机"),
            Some(code) if code == i32::from(EXIT_UNSERVABLE) => {
                say!("常驻：这台虚拟机服务不了（见上），常驻随之停止");
                return ExitCode::from(EXIT_UNSERVABLE);
            }
            code => {
                say!("常驻：子进程结束（退出码 {code:?}）");
                if matches!(guest_ram::vmx_count(&a.vmx), Ok(1)) && !nap(Duration::from_secs(5)) {
                    say!("常驻：停止");
                    return ExitCode::SUCCESS;
                }
            }
        }
        if STOP.load(Relaxed) {
            say!("常驻：停止");
            return ExitCode::SUCCESS;
        }
    }
}

/// `--stay --vmx-pid <pid>`（host/vmx-launcher 在 macOS 虚拟机开机时这样起）：只跟这一个 vmware-vmx
/// 进程。同 supervise 起不带 `--stay` 的子进程服务它（子进程跨客体重启一直服务，自己等 vmx 建好客体
/// RAM）；子进程出错且 vmx 还在就 1 s 后再起；vmx 退出（虚拟机关机）即结束：随虚拟机起停，不常驻。
fn follow(exe: &Path, child_args: &[String], pid: u32, vmx: &Path) -> ExitCode {
    let process = match guest_ram::open_vmx(pid, vmx) {
        Ok(process) => process,
        Err(e) => {
            say!("失败：打不开 vmx {pid}：{e}");
            return ExitCode::FAILURE;
        }
    };
    say!("跟随 vmx {pid}（{}）：它退出即结束；建 {STOP_FILE} 停止", vmx.display());
    loop {
        // SAFETY: 进程句柄带 SYNCHRONIZE。
        if unsafe { WaitForSingleObject(process.0, 0) } == WAIT_OBJECT_0 {
            say!("跟随：vmx {pid} 已退出，结束");
            return ExitCode::SUCCESS;
        }
        let status = match std::process::Command::new(exe).args(child_args).status() {
            Ok(status) => status,
            Err(e) => {
                say!("失败：起子进程：{e}");
                return ExitCode::FAILURE;
            }
        };
        match status.code() {
            Some(0) => {
                say!("跟随：子进程按要求停止，随之结束");
                return ExitCode::SUCCESS;
            }
            Some(code) if code == i32::from(EXIT_VM_GONE) => {
                say!("跟随：虚拟机已关机，结束");
                return ExitCode::SUCCESS;
            }
            Some(code) if code == i32::from(EXIT_UNSERVABLE) => {
                say!("跟随：这台虚拟机服务不了（见上），结束");
                return ExitCode::from(EXIT_UNSERVABLE);
            }
            code => {
                say!("跟随：子进程结束（退出码 {code:?}），1 s 后再起");
                if !nap(Duration::from_secs(1)) {
                    say!("跟随：停止");
                    return ExitCode::SUCCESS;
                }
            }
        }
    }
}

/// 命令行入口（独立进程，main.rs 调）。
pub fn main_cli() -> ExitCode {
    let a = match args() {
        Ok(a) => a,
        Err(e) => {
            say!("{e}");
            return ExitCode::from(2);
        }
    };
    if a.stay {
        return supervise(&a);
    }
    match run(a) {
        Ok(true) if VM_GONE.load(Relaxed) => ExitCode::from(EXIT_VM_GONE),
        Ok(true) => ExitCode::SUCCESS,
        Ok(false) => {
            // 库未能静默：照头文件所说不走 exit。
            say!("库未在时限内静默：直接结束进程");
            // SAFETY: 结束本进程。
            unsafe { TerminateProcess(GetCurrentProcess(), 3) };
            ExitCode::from(3)
        }
        Err(e) if e.kind() == io::ErrorKind::Unsupported => {
            say!("这台虚拟机服务不了：{e}");
            ExitCode::from(EXIT_UNSERVABLE)
        }
        Err(e) => {
            say!("失败：{e}");
            ExitCode::FAILURE
        }
    }
}
