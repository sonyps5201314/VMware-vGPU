//! VMware 宿主可执行文件（独立进程落法）：命令行入口，逻辑都在库 crate `reims_vmx` 里。
//!
//! 用法：reims-vmware-host [--stay] [--vmx <path>] [--vmx-pid <pid>] [--headless [--mode WxH]]
//!       [--no-ram-map] [--spin-us <n>] [--timer-throttle]
//! 与 vmware-vmx.exe 同一用户运行即可（复制其句柄无需管理员），reims_vgpu_c.dll 须在 PATH 中。
//! 不带 `--stay` 时虚拟机须已开机，它关机即退出。各参数的含义见 reims_vmx::serve。
//! 进程内落法（reims_vmx.dll 注入 vmx）不走本程序，见 reims_vmx::inproc。

use std::process::ExitCode;

fn main() -> ExitCode {
    reims_vmx::serve::main_cli()
}
