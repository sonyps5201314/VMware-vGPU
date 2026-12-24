//! 进程内入口：host/vmx-loader（或 vmx-shim）在 vmware-vmx 的入口钩子里加载 reims_vmx.dll、调
//! [`reims_vmx_start`]——此时在 vmx 主线程上、vmx 自己的代码还一行没跑，所以这里对 vmx 映像打的补丁
//! （退出钩子、时钟 PANIC、SVGA MSI）都先于 vmx 执行到它们，不与 vmx 赛跑。随后起一条服务线程，在 vmx 进程内
//! 把客体 RAM 交给 Reims 库当设备（serve::run 的 InProcess 落法）。导出 C 符号，以 vmx 主线程少阻塞为要：
//! 补丁打完、起好线程即返回，vmx 照常引导虚拟机。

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

/// host/vmx-loader（或 vmx-shim）在 vmx 进程内调用一次，正常在 vmx 入口之前的主线程上。
/// - `vmx_path`：这台虚拟机的 .vmx（宽串，取 memsize、命令行核对）。
/// - `log_path`：日志文件（宽串，可空；无控制台时输出改写到此）。
/// - `dir`：控制文件（`artifacts\reims-vmware-host.{stop,spin}`）相对的目录，即 vmx-host.cfg 的 dir=（宽串，
///   可空即 vmx 的工作目录——虚拟机目录）。
/// - `spin_us`：客体取走中断后自旋多少微秒再睡；u32::MAX（[`serve::SPIN_AUTO`]）即自动：借到 SVGA 的 MSI
///   时 0，否则 500（mailbox::SPIN_AUTO）。
///
/// 签名与 host/vmx-common/host_spawn.h 的 ReimsVmxStartFn 一致；两边同在构建树里、一同部署。
///
/// 返回 0 已起服务线程；1 缺 .vmx 路径；2 已起过。
///
/// # Safety
/// 三个指针须为空或指向以 NUL 结尾的宽串，仅在调用期间解引用。
#[unsafe(no_mangle)]
pub unsafe extern "C" fn reims_vmx_start(
    vmx_path: *const u16,
    log_path: *const u16,
    dir: *const u16,
    spin_us: u32,
) -> u32 {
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
    // SAFETY: 见函数契约。
    let control_dir = unsafe { wide_to_path(dir) };
    let spin = if spin_us == serve::SPIN_AUTO { "自动".to_string() } else { format!("{spin_us} us") };
    say!("进程内：reims_vmx_start（vmx={}，spin={spin}）", vmx_path.display());
    // 退出钩子先挂：vmx 退出前要停服务、等库撤设备静默，否则带活设备拆进程会在 NVIDIA 驱动里崩。
    vmx::hook_exits();
    // 建设备前中和 vmx 的"第三方时钟频率"PANIC：NVIDIA 驱动初始化会调 timeBeginPeriod，否则 vmx 自崩。
    vmx::defuse_clock_guard();
    // vmx 建 SVGA 设备（PowerOn）之前让 SVGA II 呈现 MSI 能力，客体才能登记消息中断收宿主的真中断。
    vmx::expose_svga_msi();
    let spawned = std::thread::Builder::new().name("reims-vmx".into()).spawn(move || {
        match serve::run(serve::Args::inprocess(vmx_path, control_dir, spin_us)) {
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
