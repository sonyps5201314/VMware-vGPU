//! 不让 Windows 对 vmware-vmx 和宿主自己做电源节流。
//!
//! vmx 没有窗口，Windows 11 把它当后台进程：它替客体要的计时器分辨率被忽略，客体的计时器于是
//! 按 15.6 ms 的滴答走（usleep(1000) 实际睡 15 ms），客体每等一次 GPU 应答都要多等到下一个滴答
//! （PORT-PLAN.md 5c）。vmx 自己只关了执行速度节流（ControlMask 1）；这里另把"忽略计时器分辨率"
//! 也关掉。只对该 vmx 进程的这一生有效，vmx 重启后要重设。
//!
//! 宿主自己也没有窗口，同样如此：它的 1 ms 计时器分辨率（timeBeginPeriod）要先解了这项节流才算数，
//! 否则 park_timeout 这类带超时的等待都按 15.6 ms 的滴答走，SVGA 镜像线程等客体送完一帧、等下一帧
//! 的节拍时都多等一个滴答，VMware 窗口里整屏动画只剩约 30 帧/秒（svga.rs）。

use std::io;
use std::ptr;

use windows_sys::Win32::System::Threading::{
    GetProcessInformation, OpenProcess, PROCESS_POWER_THROTTLING_CURRENT_VERSION,
    PROCESS_POWER_THROTTLING_EXECUTION_SPEED, PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
    PROCESS_POWER_THROTTLING_STATE, PROCESS_QUERY_INFORMATION, PROCESS_SET_INFORMATION,
    ProcessPowerThrottling, SetProcessInformation,
};

use crate::guest_ram::Handle;

/// 这两类节流由我们掌管（ControlMask 置位）且都不节流（StateMask 清零）。
const CONTROL: u32 = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;

/// 一个进程（vmx 或宿主自己）的电源节流设置。
pub struct Process(Handle);

impl Process {
    pub fn open(pid: u32) -> io::Result<Self> {
        // SAFETY: 普通 Win32 调用；失败返回 NULL。
        let h = unsafe { OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, 0, pid) };
        if h.is_null() {
            return Err(io::Error::last_os_error());
        }
        Ok(Self(Handle(h)))
    }

    fn state(&self) -> io::Result<PROCESS_POWER_THROTTLING_STATE> {
        let mut s = PROCESS_POWER_THROTTLING_STATE {
            Version: PROCESS_POWER_THROTTLING_CURRENT_VERSION,
            ControlMask: 0,
            StateMask: 0,
        };
        // SAFETY: 缓冲区是一个完整的 PROCESS_POWER_THROTTLING_STATE。
        let ok = unsafe {
            GetProcessInformation(
                self.0.0,
                ProcessPowerThrottling,
                ptr::from_mut(&mut s).cast(),
                size_of_val(&s) as u32,
            )
        };
        if ok == 0 { Err(io::Error::last_os_error()) } else { Ok(s) }
    }

    /// 不是我们要的状态就重设：返回重设前的 (ControlMask, StateMask)，已是则 None。`timers` 为假时
    /// 反过来让 Windows 忽略 vmx 的计时器分辨率请求（诊断用，同 vmx 自己的设置下的情形）。
    pub fn unthrottle(&self, timers: bool) -> io::Result<Option<(u32, u32)>> {
        let now = self.state()?;
        let state = if timers { 0 } else { PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION };
        if now.ControlMask & CONTROL == CONTROL && now.StateMask & CONTROL == state {
            return Ok(None);
        }
        let want = PROCESS_POWER_THROTTLING_STATE {
            Version: PROCESS_POWER_THROTTLING_CURRENT_VERSION,
            ControlMask: now.ControlMask | CONTROL,
            StateMask: now.StateMask & !CONTROL | state,
        };
        // SAFETY: 传入一个完整的 PROCESS_POWER_THROTTLING_STATE。
        let ok = unsafe {
            SetProcessInformation(
                self.0.0,
                ProcessPowerThrottling,
                ptr::from_ref(&want).cast(),
                size_of_val(&want) as u32,
            )
        };
        if ok == 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(Some((now.ControlMask, now.StateMask)))
    }
}
