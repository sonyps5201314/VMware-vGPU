//! 进程内入口：reims_vmx.dll 被 host/vmx-loader 注入 vmware-vmx 后，由它调 [`reims_vmx_start`] 起一条
//! 服务线程，在 vmx 进程内把客体 RAM 交给 Reims 库当设备（serve::run 的 InProcess 落法）。导出 C 符号，
//! 以 vmx 主线程不阻塞为要：起好线程即返回，vmx 照常引导虚拟机。

use std::ffi::OsString;
use std::os::windows::ffi::OsStringExt;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering::*};

use crate::{say, serve, vmx};

/// 只起一次。
static STARTED: AtomicBool = AtomicBool::new(false);

/// 读以 NUL 结尾的宽串为路径；空指针或空串返回 None。
///
/// # Safety
/// `p` 为空，或指向以 NUL 结尾的宽串。
unsafe fn wide_to_path(p: *const u16) -> Option<PathBuf> {
    if p.is_null() {
        return None;
    }
    let mut len = 0usize;
    // SAFETY: 调用者保证以 NUL 结尾。
    while unsafe { *p.add(len) } != 0 {
        len += 1;
    }
    if len == 0 {
        return None;
    }
    // SAFETY: p..p+len 可读。
    let slice = unsafe { std::slice::from_raw_parts(p, len) };
    Some(PathBuf::from(OsString::from_wide(slice)))
}

/// host/vmx-loader 在 vmx 进程内调用一次。
/// - `vmx_path`：这台虚拟机的 .vmx（宽串，取 memsize、命令行核对）。
/// - `log_path`：日志文件（宽串，可空；无控制台时输出改写到此）。
/// - `spin_us`：客体取走中断后自旋多少微秒再睡。
///
/// 返回 0 已起服务线程；1 缺 .vmx 路径；2 已起过。
///
/// # Safety
/// 两个指针须为空或指向以 NUL 结尾的宽串，仅在调用期间解引用。
#[unsafe(no_mangle)]
pub unsafe extern "C" fn reims_vmx_start(vmx_path: *const u16, log_path: *const u16, spin_us: u32) -> u32 {
    if STARTED.swap(true, SeqCst) {
        return 2;
    }
    // SAFETY: 见函数契约。
    if let Some(log) = unsafe { wide_to_path(log_path) } {
        let _ = crate::log::to_file(&log);
    }
    // SAFETY: 见函数契约。
    let Some(vmx_path) = (unsafe { wide_to_path(vmx_path) }) else {
        say!("进程内：reims_vmx_start 缺 .vmx 路径");
        return 1;
    };
    say!("进程内：reims_vmx_start（vmx={}，spin={spin_us} us）", vmx_path.display());
    // 退出钩子先挂：vmx 退出前要停服务、等库撤设备静默，否则带活设备拆进程会在 NVIDIA 驱动里崩。
    vmx::hook_exits();
    // 建设备前中和 vmx 的"第三方时钟频率"PANIC：NVIDIA 驱动初始化会调 timeBeginPeriod，否则 vmx 自崩。
    vmx::defuse_clock_guard();
    let spawned = std::thread::Builder::new().name("reims-vmx".into()).spawn(move || {
        match serve::run(serve::Args::inprocess(vmx_path, spin_us)) {
            Ok(quiet) => say!("进程内：服务结束（静默{}）", if quiet { "完" } else { "超时" }),
            Err(e) => say!("进程内：服务出错：{e}"),
        }
        // 无论成败都放行 exit 钩子（出错时设备已在 run 内释放）。
        vmx::mark_quiesced();
    });
    if spawned.is_err() {
        say!("进程内：起服务线程失败");
        vmx::mark_quiesced();
        return 1;
    }
    0
}
