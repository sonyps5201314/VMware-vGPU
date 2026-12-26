//! VMware 宿主：把运行中 VMware 虚拟机的客体 RAM 交给 Reims 宿主库，充当 reims-graphics 设备。
//!
//! 两种落法共用 serve.rs 的 run()：
//! - 独立进程（可执行文件 main.rs）：按 `--vmx`/`--vmx-pid` 找到 vmware-vmx，复制它的客体 RAM
//!   section 映射进本进程，隔进程边界服务。
//! - 进程内（本 crate 的 cdylib，reims_vmx.dll）：host/vmx-loader 在 macOS 虚拟机开机时把本 DLL
//!   注入 vmware-vmx，调 [`inproc::reims_vmx_start`] 在 vmx 进程内直接服务——客体内存就在本进程里，
//!   客体 doorbell 走 VMware backdoor 裸命令同步进来（vmx.rs 在 vmx 的命令表里登记），宿主回中断借
//!   SVGA 设备的中断线真发 MSI，不再隔进程、不再轮询。目的是把 MMIO 往返的延迟压到微秒级。
//!
//! 设备的 BAR 在 OpenCore UEFI/ReservedMemory 预留的客体 RAM 中（PORT-PLAN.md 5b）：BAR 0 是一页
//! 信箱（mailbox.rs），BAR 2 是库的 region（region_memory）。客体侧由 guest/vmware-pci 的 nub kext
//! 以同样的物理地址发布这台 PCI 设备，上游 kext 不改匹配直接绑定。BAR 0 之下另有一段预留的镜像区：
//! svga.rs 把显示器逐帧写进去，客体的 ReimsSvgaScanout 把它送上 VMware 自己的窗口。

mod console;
mod gpu;
mod guest_ram;
pub mod inproc;
pub mod log;
pub mod mailbox;
mod rvg;
pub mod serve;
mod svga;
mod throttle;
mod vmx;
