//! 用户选的 GPU：开始菜单的「VMware-vGPU 显卡切换」（host/gpu-select）写 `HKCU\Software\VMware-vGPU` 的
//! `Gpu` 值，本后端每次建设备前按它设好本进程的 `MESA_VK_DEVICE_SELECT`（[`Running::apply`]）。
//!
//! 上游库按 `MESA_VK_DEVICE_SELECT` 等变量（`vendor:device`，十六进制）挑 GPU，每次建 rt 设备都重读，不缓存
//! （reims-vgpu-vulkan 的 device_choice.rs，`SELECTION_VARIABLES`）；本后端每次客体启动建一台设备、客体重启时
//! 释放（serve.rs），最后一台释放后库也放掉 rt 设备。所以用户改了选择，重启 macOS 就换卡，不必关虚拟机电源。
//! 运行中的 macOS 换不了：客体的 Metal 对象都在 rt 设备上，换卡等于设备拔出再插入，而 WindowServer 运行中
//! 来了 GPU 会断言退出。
//!
//! `Gpu` 为空、`auto` 或没有这个值：库的缺省（先独显，再核显），本进程环境里原有的 `MESA_VK_DEVICE_SELECT`
//! （用户自己设的，或启动器按 vmx-host.cfg 的 env= 补的）照旧。否则须是 `vvvv:dddd`（各 1 到 4 位十六进制），
//! 不合格的按缺省并记一行警告；库找不到它点名的 GPU（拔掉了、低于 Vulkan 1.2）时也退回缺省，自己记警告。
//!
//! 本次用的选择记在 `HKCU\Software\VMware-vGPU\Running`（易失键，注销或重启 Windows 即清）：值名是 .vmx 的完整
//! 路径，数据 `pid|选择`（`auto` 或 `vendor:device`），显卡切换界面据此标出哪台在跑的虚拟机要重启 macOS 才生效；
//! 服务结束时删（[`Running`] 析构）。

use std::ffi::OsString;
use std::os::windows::ffi::OsStrExt;
use std::path::Path;
use std::ptr;

use windows_sys::Win32::Foundation::ERROR_SUCCESS;
use windows_sys::Win32::System::Registry::{
    HKEY, HKEY_CURRENT_USER, KEY_SET_VALUE, REG_OPTION_VOLATILE, REG_SZ, RRF_RT_REG_SZ, RegCloseKey,
    RegCreateKeyExW, RegDeleteValueW, RegGetValueW, RegSetValueExW,
};

use crate::say;

/// 选择所在的键（HKCU 下）与值名。
pub const KEY: &str = r"Software\VMware-vGPU";
pub const VALUE: &str = "Gpu";
/// 在跑的虚拟机各自用的选择（HKCU 下的易失键）。
pub const RUNNING_KEY: &str = r"Software\VMware-vGPU\Running";
/// 上游库读的选择变量之首（device_choice.rs 的 `SELECTION_VARIABLES[0]`）。
const VAR: &str = "MESA_VK_DEVICE_SELECT";

/// 用户的选择。
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Choice {
    /// 库的缺省。
    Auto,
    /// `vendor:device`，规范成小写、各 4 位。
    Device(String),
}

impl Choice {
    /// 注册表里的写法（`auto` 或 `vvvv:dddd`）。
    pub fn as_str(&self) -> &str {
        match self {
            Choice::Auto => "auto",
            Choice::Device(d) => d,
        }
    }

    /// 解析 `Gpu` 值：空或 `auto`（不分大小写）为缺省；`vendor:device` 规范成小写各 4 位；其余为 `Err`。
    pub fn parse(s: &str) -> Result<Choice, ()> {
        let s = s.trim();
        if s.is_empty() || s.eq_ignore_ascii_case("auto") {
            return Ok(Choice::Auto);
        }
        let (v, d) = s.split_once(':').ok_or(())?;
        let id = |x: &str| {
            if (1..=4).contains(&x.len()) && x.bytes().all(|b| b.is_ascii_hexdigit()) {
                u16::from_str_radix(x, 16).map_err(|_| ())
            } else {
                Err(())
            }
        };
        Ok(Choice::Device(format!("{:04x}:{:04x}", id(v)?, id(d)?)))
    }
}

fn wide(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(Some(0)).collect()
}

/// 此刻的 `Gpu` 值：没有这个值或读不出来为 `None`。
fn read_value() -> Option<String> {
    let key = wide(KEY);
    let value = wide(VALUE);
    let mut buf = [0u16; 128];
    let mut bytes = std::mem::size_of_val(&buf) as u32;
    // SAFETY: 键名、值名以 0 结尾；buf 与 bytes 给出可写的缓冲及其字节数。
    let st = unsafe {
        RegGetValueW(
            HKEY_CURRENT_USER,
            key.as_ptr(),
            value.as_ptr(),
            RRF_RT_REG_SZ,
            ptr::null_mut(),
            buf.as_mut_ptr().cast(),
            &mut bytes,
        )
    };
    if st != ERROR_SUCCESS {
        return None;
    }
    let n = (bytes as usize / 2).min(buf.len());
    let s = &buf[..n];
    let end = s.iter().position(|&c| c == 0).unwrap_or(s.len());
    Some(String::from_utf16_lossy(&s[..end]))
}

/// 用户此刻的选择（读不到或不合格时为缺省，后者记警告）。
pub fn read_choice() -> Choice {
    match read_value() {
        None => Choice::Auto,
        Some(s) => Choice::parse(&s).unwrap_or_else(|()| {
            say!("警告：HKCU\\{KEY} 的 {VALUE} 值「{s}」不是 auto 或 vendor:device（十六进制）：按库的缺省挑 GPU");
            Choice::Auto
        }),
    }
}

/// 一台虚拟机的服务期间：每次建设备前 [`apply`](Running::apply)，结束时删掉它在 Running 下的记录。
pub struct Running {
    /// .vmx 的完整路径（Running 下的值名），以 0 结尾。
    name: Vec<u16>,
    pid: u32,
    /// 本进程环境里原有的选择变量（选缺省时恢复成它）。
    original: Option<OsString>,
    recorded: bool,
}

impl Running {
    pub fn new(vmx: &Path, pid: u32) -> Running {
        let full = std::path::absolute(vmx).unwrap_or_else(|_| vmx.to_path_buf());
        Running {
            name: full.as_os_str().encode_wide().chain(Some(0)).collect(),
            pid,
            original: std::env::var_os(VAR),
            recorded: false,
        }
    }

    /// 读用户此刻的选择，设好本进程的选择变量，记进 Running；建设备之前调。
    pub fn apply(&mut self) -> Choice {
        let choice = read_choice();
        // SAFETY: Windows 上 set_var / remove_var 调 SetEnvironmentVariableW，与库读它的
        // GetEnvironmentVariableW 由系统串行；读它的是本线程随后的建设备。
        match (&choice, &self.original) {
            (Choice::Device(d), _) => unsafe { std::env::set_var(VAR, d) },
            (Choice::Auto, Some(v)) => unsafe { std::env::set_var(VAR, v) },
            (Choice::Auto, None) => unsafe { std::env::remove_var(VAR) },
        }
        match (&choice, &self.original) {
            (Choice::Device(d), _) => say!("显卡：按用户的选择用 {d}（{VAR}；库找不到它时退回缺省）"),
            (Choice::Auto, Some(v)) => say!("显卡：用户选自动，环境里原有的 {VAR}={} 照旧", v.to_string_lossy()),
            (Choice::Auto, None) => say!("显卡：自动（库的缺省：先独显，再核显）"),
        }
        self.recorded = record(&self.name, &format!("{}|{}", self.pid, choice.as_str()));
        choice
    }
}

impl Drop for Running {
    fn drop(&mut self) {
        if self.recorded {
            forget(&self.name);
        }
    }
}

/// 在 Running 下写 `name` = `data`；写不进返回 false（界面只是少一条，不影响服务）。
fn record(name: &[u16], data: &str) -> bool {
    let key = wide(RUNNING_KEY);
    let mut h: HKEY = ptr::null_mut();
    // SAFETY: 键名以 0 结尾；h 接收打开的键，用完关闭。
    let st = unsafe {
        RegCreateKeyExW(
            HKEY_CURRENT_USER,
            key.as_ptr(),
            0,
            ptr::null(),
            REG_OPTION_VOLATILE,
            KEY_SET_VALUE,
            ptr::null(),
            &mut h,
            ptr::null_mut(),
        )
    };
    if st != ERROR_SUCCESS {
        return false;
    }
    let data = wide(data);
    // SAFETY: h 有效；data 以 0 结尾，字节数含结尾的 0。
    let st = unsafe { RegSetValueExW(h, name.as_ptr(), 0, REG_SZ, data.as_ptr().cast(), (data.len() * 2) as u32) };
    // SAFETY: h 有效。
    unsafe { RegCloseKey(h) };
    st == ERROR_SUCCESS
}

/// 删掉 Running 下的 `name`。
fn forget(name: &[u16]) {
    let key = wide(RUNNING_KEY);
    let mut h: HKEY = ptr::null_mut();
    // SAFETY: 同 record；键已在（易失键，不会被这里新建成持久的：已有的键保持原来的选项）。
    let st = unsafe {
        RegCreateKeyExW(
            HKEY_CURRENT_USER,
            key.as_ptr(),
            0,
            ptr::null(),
            REG_OPTION_VOLATILE,
            KEY_SET_VALUE,
            ptr::null(),
            &mut h,
            ptr::null_mut(),
        )
    };
    if st == ERROR_SUCCESS {
        // SAFETY: h 有效，name 以 0 结尾。
        unsafe {
            RegDeleteValueW(h, name.as_ptr());
            RegCloseKey(h);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::Choice;

    #[test]
    fn parses_auto_and_ids() {
        assert_eq!(Choice::parse(""), Ok(Choice::Auto));
        assert_eq!(Choice::parse("  AUTO "), Ok(Choice::Auto));
        assert_eq!(Choice::parse("8086:A788"), Ok(Choice::Device("8086:a788".into())));
        assert_eq!(Choice::parse("10de:28e0"), Ok(Choice::Device("10de:28e0".into())));
        assert_eq!(Choice::parse("1002:15bf"), Ok(Choice::Device("1002:15bf".into())));
        assert_eq!(Choice::parse("8:1"), Ok(Choice::Device("0008:0001".into())));
    }

    #[test]
    fn refuses_what_is_no_id() {
        for bad in ["8086", "8086:", ":a788", "8086:a7888", "80860:a788", "xx:yy", "8086:a788:1", "pci-0000_03_00_0"] {
            assert_eq!(Choice::parse(bad), Err(()), "{bad}");
        }
    }
}
