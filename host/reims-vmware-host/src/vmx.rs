//! 进程内后端用到的 vmware-vmx.exe 内部结构：VMware backdoor 命令表、vCPU 寄存器、中断路由、退出。
//! 逆向见 evidence/2026-12-24/in-process-transport/vmx-re.txt（26.5.0 build 25993741）。
//!
//! 本机 vmx 被 unlocker 改过，所以不认哈希：按"已知构建的 RVA + 逐处核对字节"定位（[`resolve`]），
//! 核对不过就整体停用（install/pulse 变 no-op，退回信箱槽轮询）。启用时：
//! - [`install`] 把命令 0x2A 登记进 vmx 的命令表：客体执行 `in eax,dx`（端口 0x5658、魔数 0x564D5868、
//!   ecx 低 16 位 = 0x2A）即同步进 [`handler`]，在当前 vCPU 线程上读客体寄存器、直接读写 Reims 设备的
//!   MMIO，把答案写回寄存器。一次 doorbell 往返不再跨进程、不再轮询。
//! - [`expose_svga_msi`] 在 vmx 建 SVGA 设备之前改它的配置空间初始化，让 SVGA II 也呈现一个 MSI 能力
//!   （vmx 原样只给 x86 版从不选用的 SVGA3 建，任何客体见到的 SVGA II 都只有 INTx），并挂 PCI 复位钩子
//!   清 MSI 使能。
//! - [`pulse`] 借 SVGA 设备的中断路由给客体真发一次中断：raise_interrupt 在置了待处理位后调它。客体
//!   ReimsSvgaScanout 登记了 SVGA 的消息中断，route0 即成 APIC MSI（类型 2），电平 0→1 同步投递一次；
//!   其余类型（INTx 等）与未就位时 no-op。INTx 不投：vmx 的 INTx 线由 vCPU 线程按计数异步对账，
//!   宿主背靠背的置位/复位会在 vCPU 采样之前抵消，客体收不到（实测 0 次）。
//! - [`hook_exits`] 在 vmx 的导入表挂 exit/_exit/ExitProcess：vmx 退出前先停服务、等库撤设备静默，免得
//!   带着活设备拆进程在 NVIDIA 驱动里崩。

use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicU32, AtomicU64, AtomicUsize, Ordering::*};
use std::sync::{Mutex, OnceLock};
use std::sync::mpsc;
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress};
use windows_sys::Win32::System::Memory::{PAGE_EXECUTE_READWRITE, PAGE_PROTECTION_FLAGS, VirtualProtect};
use windows_sys::Win32::System::Threading::GetCurrentProcess;
use windows_sys::core::w;

#[link(name = "kernel32")]
unsafe extern "system" {
    fn FlushInstructionCache(process: *mut c_void, base: *const c_void, size: usize) -> i32;
}

unsafe extern "C" {
    /// UCRT 的 _strdup：vmx 登记 backdoor 命令时就用它复制名字（sub_1404529B0 → sub_1406414A0），拆 backdoor
    /// 时用 UCRT 的 free 逐项释放（见 [`table_name`]）。与 vmx 共用同一个 ucrtbase 堆。
    fn _strdup(s: *const u8) -> *mut u8;
}

use crate::mailbox::{self, Page};
use crate::rvg::{Device, RGFX_REG_STATUS, RVG_GRAPHICS_MSIX_OFFSET};
use crate::say;

/// 我们占用的 backdoor 命令号（open-vm-tools 标注"不再使用"的 TIMER_SPONGE）。
const CMD: u32 = 0x2A;
/// 客体执行 backdoor 前 eax 须为此魔数（这里只用于文档；vmx 的分派已校过）。
const _MAGIC: u32 = 0x564D_5868;

// ecx 高 16 位是操作；寄存器按 x86 编码：1 ecx、3 ebx、6 esi。
const OP_READ: u32 = 0;
const OP_WRITE: u32 = 1;
const OP_POLL: u32 = 2;
const OP_HELLO: u32 = 3;
const REG_ECX: u32 = 1;
const REG_EBX: u32 = 3;
const REG_ESI: u32 = 6;

// 回给客体的状态（写进 ebx，带 "RVM\0" 前缀便于客体校验）；读的数据在 eax（处理函数返回值）。
const STATUS_PREFIX: u32 = 0x5256_4D00;
const ST_OK: u32 = 0;
const ST_DEFERRED: u32 = 1;
const ST_BADOFF: u32 = 2;
const ST_BADOP: u32 = 3;
/// HELLO 的 eax 回值：客体据此确认快路径在（未登记的命令号返回 0xFFFFFFFF）。
const HELLO_REPLY: u32 = 0x5256_4D01;

// 已知构建（26.5.0 build 25993741）的校验值。首选基址 0x140000000，运行时按实际基址重定位。
const TIME_DATE_STAMP: u32 = 0x6B16_FF94;
/// 原始 SizeOfImage。Detours 注入导入表不改它，vmx-loader 又在 DllMain 里 DetourRestoreAfterWith 还原了
/// PE 头，壳的侧载更不碰映像，所以按原值精确核对。
const SIZE_OF_IMAGE: u32 = 0x01DC_0000;

// 相对基址的偏移（RVA）。
const RVA_DISPATCH: usize = 0x452BF8; // 分派里核对字节的点
const RVA_REG_READ: usize = 0x617D50;
const RVA_REG_WRITE: usize = 0x617F70;
const RVA_SET_LEVEL: usize = 0x6120D0;
const RVA_SET_LEVEL_TARGET: usize = 0x611960; // set_level 的 E9 跳转目标
const RVA_TABLE: usize = 0x1417DF8; // 命令表（0x6C 项 × 0x28 字节）
const RVA_SVGA_DEV_PTR: usize = 0x140B5C0; // 存 SVGA 设备结构指针的位置
const RVA_SVGA_SIG: usize = 0x50A341; // 核对字节的点（引用上面的指针）
/// SVGA 设备 PCI 配置空间初始化（sub_140509530，bora\devices\svga\pciSvga.c）里建 MSI/MSI-X 的一段。
/// vmx 只给设备类型 3（SVGA3，PCI 0x0406）建这两个能力，类型 2（SVGA II，0x0405）走 +0x17 的 jnz 把两者
/// 清零；而 x86 版从不选类型 3（sub_1404CE6C0 读了 svga.allowSVGA3 又丢掉，类型只在 vgaOnly 的 1 与 2
/// 之间选）。所以 SVGA II 对任何客体都只有 INTx，不是针对 macOS。见 [`expose_svga_msi`]。
const RVA_SVGA_CFG_MSI: usize = 0x509687;
/// 上面那段里的 jnz（类型≠3 → 清零那支）与 MSI 建好后接着建 MSI-X 的第一条，各自相对段首的偏移。
const SVGA_CFG_MSI_JNZ: usize = 0x17;
const SVGA_CFG_MSI_TAIL: usize = 0x2A;
/// SVGA 的静态配置空间结构（word_14140B5D8）：头 0x40 字节是标准配置头，其后是各能力的结构。
const RVA_SVGA_CFG: usize = 0x140B5D8;
/// 结构里存 MSI 能力在配置空间里偏移的字节（0 = 不呈现；访问函数按它分派 MSI 那段）。
const CFG_MSI_OFFSET: usize = 0x68;
/// SVGA 配置空间的访问函数 sub_140509250(reg, flags, *data)：flags 1 写、2 读。
const RVA_SVGA_CFG_ACCESS: usize = 0x509250;
const CFG_WRITE: u32 = 1;
/// SVGA 的异步操作表（off_140BB3EC0，sub_140420E80 按下标分派）与其中的 PCI 复位项（第 4 项，
/// sub_14041D6E0：jmp 到配置空间复位 sub_14050A690）。
const RVA_SVGA_OPS: usize = 0xBB3EC0;
const SVGA_OP_PCI_RESET: usize = 4;
const RVA_SVGA_PCI_RESET: usize = 0x41D6E0;
const RVA_SVGA_PCI_RESET_TARGET: usize = 0x50A690;

const TABLE_ENTRY: usize = 0x28;
const ENT_HANDLER: usize = 0x00;
const ENT_NAME: usize = 0x08;
const ENT_CLIENT: usize = 0x10;
const ENT_LOCK: usize = 0x18;
const ENT_REGISTERED: usize = 0x20;
const ENT_FLAGS: usize = 0x21;
/// SVGA 设备结构里中断路由数组的偏移；route0 的类型在 +4（0 INTx 线，2 APIC MSI），屏蔽字节在 +0x24
/// （MSI 时为命令寄存器的总线主控位取反：屏蔽着则 0→1 只记待处理、不投递）。
const SVGA_ROUTE0: usize = 0x830;
const ROUTE_TYPE: usize = 0x04;
const ROUTE_MASKED: usize = 0x24;
const ROUTE_TYPE_APIC_MSI: u32 = 2;

/// 登记用的命令名。写进表项的是它在 UCRT 堆上的副本（[`table_name`]），不是这个静态串本身。
static NAME: &[u8] = b"reimsVgpu\0";
/// 我们放进表项的名字副本（0 = 还没复制过）。
static NAME_COPY: AtomicUsize = AtomicUsize::new(0);

/// 给表项 `e` 的名字：UCRT 堆上的副本，表项里已是我们上次那份就沿用。
///
/// vmx 拆 backdoor 时（sub_1404516F0，PowerOff）对 0x6C 项逐项 `free(名字)` 再把整表清零，与它登记时
/// `_strdup` 复制名字配套；分派从不读名字。所以表项里只能放 UCRT 堆上的串：早先放静态串，每次关机 vmx 都
/// 在这里把堆弄坏、以 0xC0000374 结束。名字由表持有——撤销时不动它、也不释放（拆 backdoor 时 vmx 释放，
/// 下一纪元登记时沿用），免得与 vmx 的拆除重复释放。复制失败就放 0（free(NULL) 无事）。
fn table_name(e: usize) -> usize {
    // SAFETY: 表项在映像内，按原子读。
    let cur = unsafe { (*((e + ENT_NAME) as *const AtomicUsize)).load(Acquire) };
    let ours = NAME_COPY.load(Acquire);
    if cur != 0 && cur == ours {
        return cur;
    }
    // SAFETY: NAME 以 NUL 结尾。
    let copy = unsafe { _strdup(NAME.as_ptr()) } as usize;
    NAME_COPY.store(copy, Release);
    copy
}

/// 字节签名：0..=255 精确，-1 通配。
type Sig = &'static [i16];
const SIG_DISPATCH: Sig = &[
    0x81, 0xFB, 0x68, 0x58, 0x4D, 0x56, 0x44, 0x0F, 0xB7, 0xF8, 0xBB, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x85, -1, -1, -1,
    -1, 0x41, 0x83, 0xFF, 0x6C,
];
const SIG_REG_READ: Sig = &[
    0x8B, 0x15, -1, -1, -1, -1, 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00, 0x41, 0xB8, 0xF4, 0x2E, 0x00,
    0x00, 0x48, 0x8B, 0x04, 0xD0, 0x48, 0x63, 0xD1, 0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x42, 0x8B, 0x04, 0x00, 0xFF,
    0xC8, 0x48, 0x8B, 0x04, 0xC1, 0x8B, 0x44, 0xD0, 0x20, 0xC3,
];
const SIG_REG_WRITE: Sig = &[
    0x44, 0x8B, 0x05, -1, -1, -1, -1, 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00, 0x4C, 0x63, 0xC9, 0xB9,
    0xF4, 0x2E, 0x00, 0x00, 0x4A, 0x8B, 0x04, 0xC0, 0x44, 0x8B, 0x04, 0x08, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x41,
    0xFF, 0xC8, 0x4A, 0x8B, 0x0C, 0xC0, 0x42, 0x89, 0x54, 0xC9, 0x20, 0xC3,
];
const SIG_SET_LEVEL: Sig = &[0x44, 0x8B, 0xC2, 0x45, 0x33, 0xC9, 0x33, 0xD2, 0xE9, -1, -1, -1, -1];
const SIG_SVGA: Sig = &[
    0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x48, 0x81, 0xC1, 0x30, 0x08, 0x00, 0x00, 0x48, 0x03, 0xCB, 0xE8,
];
/// RVA_SVGA_CFG_MSI 起的整段（到 sub_140509530 的尾声前），rbx = 配置空间结构，rsi = 上一个能力的
/// next 字节，dil = 下一个能力的偏移。
const SIG_SVGA_CFG_MSI: Sig = &[
    0x48, 0x8B, 0x05, -1, -1, -1, -1, // mov rax, [svga_dev]
    0x48, 0x8D, 0x4B, 0x50, // lea rcx, [rbx+50h]（MSI 能力结构）
    0xBA, 0x80, 0x00, 0x00, 0x00, // mov edx, 80h（控制字：64 位地址、1 个向量、无逐向量屏蔽）
    0x83, 0xB8, 0x08, 0x08, 0x00, 0x00, 0x03, // cmp dword [rax+808h], 3（设备类型）
    0x75, 0x45, // +0x17 jnz → +0x5E 清零那支
    0x66, 0x83, 0x4B, 0x06, 0x10, // or word [rbx+6], 10h（状态：有能力链）
    0x40, 0x88, 0x3E, // mov [rsi], dil（上一个能力的 next 指向它）
    0x40, 0x88, 0x7B, 0x68, // mov [rbx+68h], dil（记下 MSI 能力的偏移）
    0xE8, -1, -1, -1, -1, // call sub_1404E5740（建 MSI 能力：ID 5、控制字 edx）
    0x0F, 0xB6, 0x43, 0x68, // +0x2A movzx eax, byte [rbx+68h]（以下建 MSI-X，表在 BAR0）
    0x48, 0x8D, 0x4B, 0x70, 0x04, 0x18, 0x88, 0x43, 0x51, 0x88, 0x83, 0x98, 0x00, 0x00, 0x00, 0xE8, -1, -1, -1, -1,
    0xBA, 0x08, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x4B, 0x70, 0x41, 0xB9, 0x00, 0x30, 0x00, 0x00, 0x41, 0xB8, 0x00, 0x20,
    0x00, 0x00, 0xE8, -1, -1, -1, -1, 0xEB, 0x0E, // … call sub_1404F3800; jmp 尾声
    0xE8, -1, -1, -1, -1, // +0x5E call sub_1404E5760（清零 MSI）
    0x48, 0x8D, 0x4B, 0x70, // +0x63 lea rcx, [rbx+70h]
    0xE8, -1, -1, -1, -1, // call sub_1404F38A0（清零 MSI-X）
];
/// sub_140509250 入口：push rbx; sub rsp,40h; mov rbx,[svga_dev]; mov r10d,edx; shr ecx,2; and ecx,3FFh。
const SIG_SVGA_CFG_ACCESS: Sig = &[
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B, 0x1D, -1, -1, -1, -1, 0x44, 0x8B, 0xD2, 0xC1, 0xE9, 0x02, 0x81,
    0xE1, 0xFF, 0x03, 0x00, 0x00,
];

/// 定位到的 vmx 内部（地址存为 usize，自带 Send+Sync）。
struct Vmx {
    base: usize,
    reg_read: usize,
    reg_write: usize,
    set_level: usize,
    table: usize,
    svga_dev_ptr: usize,
}

impl Vmx {
    fn reg(&self, idx: u32) -> u32 {
        // SAFETY: 地址经签名核对；在当前 vCPU 线程调用。
        let f: unsafe extern "C" fn(u32) -> u32 = unsafe { std::mem::transmute(self.reg_read) };
        unsafe { f(idx) }
    }
    fn set_reg(&self, idx: u32, value: u32) {
        // SAFETY: 同上。
        let f: unsafe extern "C" fn(u32, u32) = unsafe { std::mem::transmute(self.reg_write) };
        unsafe { f(idx, value) }
    }
    fn level(&self, route: usize, level: u32) {
        // SAFETY: route 指向 SVGA 设备的路由对象；set_level 可在任意线程调。
        let f: unsafe extern "C" fn(*mut c_void, u32) = unsafe { std::mem::transmute(self.set_level) };
        unsafe { f(route as *mut c_void, level) }
    }
    fn entry(&self, cmd: u32) -> usize {
        self.table + cmd as usize * TABLE_ENTRY
    }
    fn registered(&self, cmd: u32) -> bool {
        // SAFETY: 表项在映像内；按原子字节读。
        unsafe { (*((self.entry(cmd) + ENT_REGISTERED) as *const AtomicU8)).load(Acquire) != 0 }
    }
    fn handler_set(&self, cmd: u32) -> bool {
        // SAFETY: 同上。
        unsafe { (*((self.entry(cmd) + ENT_HANDLER) as *const AtomicUsize)).load(Acquire) != 0 }
    }
}

static VMX: OnceLock<Option<Vmx>> = OnceLock::new();

fn vmx() -> Option<&'static Vmx> {
    VMX.get_or_init(resolve).as_ref()
}

/// 核对 `at` 处的字节与签名是否相符。
///
/// # Safety
/// `at..at+pat.len()` 须可读。
unsafe fn sig_ok(at: usize, pat: Sig) -> bool {
    pat.iter().enumerate().all(|(i, &b)| {
        // SAFETY: 调用者保证可读。
        b < 0 || unsafe { *((at + i) as *const u8) } as i16 == b
    })
}

/// 按 RVA + 字节核对定位 vmx 内部；任何一处不符返回 None。
fn resolve() -> Option<Vmx> {
    // SAFETY: GetModuleHandleW(NULL) 返回本进程主映像（vmware-vmx.exe）基址，其 PE 头与下列地址
    // 在进程存活期一直映射。
    unsafe {
        let base = GetModuleHandleW(std::ptr::null()) as usize;
        if base == 0 {
            say!("进程内：取不到主映像基址");
            return None;
        }
        // PE 头：e_lfanew @ 0x3C；签名 'PE\0\0'；TimeDateStamp @ nt+8；SizeOfImage @ nt+0x50。
        let e_lfanew = *((base + 0x3C) as *const u32) as usize;
        let nt = base + e_lfanew;
        let pe = *(nt as *const u32);
        let tds = *((nt + 8) as *const u32);
        let soi = *((nt + 0x50) as *const u32);
        if pe != 0x0000_4550 {
            say!("进程内：PE 签名不符（{pe:#x}）");
            return None;
        }
        if tds != TIME_DATE_STAMP {
            say!("进程内：vmx 构建时间戳不符（{tds:#x}，期望 {TIME_DATE_STAMP:#x}）");
            return None;
        }
        if soi != SIZE_OF_IMAGE {
            say!("进程内：vmx 映像大小不符（SizeOfImage {soi:#x}，期望 {SIZE_OF_IMAGE:#x}）");
            return None;
        }
        // 四处函数 + SVGA 引用点逐字节核对；任一不符即停用并报出是哪一处。
        for (name, rva, pat) in [
            ("dispatch", RVA_DISPATCH, SIG_DISPATCH),
            ("reg_read", RVA_REG_READ, SIG_REG_READ),
            ("reg_write", RVA_REG_WRITE, SIG_REG_WRITE),
            ("set_level", RVA_SET_LEVEL, SIG_SET_LEVEL),
            ("svga", RVA_SVGA_SIG, SIG_SVGA),
        ] {
            if !sig_ok(base + rva, pat) {
                say!("进程内：vmx 代码签名不符于 {name}（RVA {rva:#x}）");
                return None;
            }
        }
        // set_level 再验 E9 跳转目标以区分它的变体。
        let set_level = base + RVA_SET_LEVEL;
        let rel = *((set_level + 9) as *const i32);
        let target = (set_level as isize + 13 + rel as isize) as usize;
        if target != base + RVA_SET_LEVEL_TARGET {
            say!("进程内：set_level 跳转目标不符（RVA {:#x}）", target.wrapping_sub(base));
            return None;
        }
        Some(Vmx {
            base,
            reg_read: base + RVA_REG_READ,
            reg_write: base + RVA_REG_WRITE,
            set_level,
            table: base + RVA_TABLE,
            svga_dev_ptr: base + RVA_SVGA_DEV_PTR,
        })
    }
}

/// 快路径的上下文（泄漏成稳定地址，作命令表项的 clientData；撤销时 drain 完在途处理函数再释放）。
struct Context {
    device: Device,
    page: Page,
    reset_tx: mpsc::Sender<()>,
    reset_pending: AtomicBool,
}
// SAFETY: 只经原子字段与 Device（库允许任意线程用）访问。
unsafe impl Sync for Context {}

/// 当前在 [`handler`] 里的 vCPU 线程数：撤销命令前要等它归零。
static INFLIGHT: AtomicU32 = AtomicU32::new(0);
/// 经 backdoor 快路径服务的读/写次数（对照 mailbox 槽的 READS/WRITES，看客体是否切到了快路径）。
pub static BDOOR_READS: AtomicU64 = AtomicU64::new(0);
pub static BDOOR_WRITES: AtomicU64 = AtomicU64::new(0);
/// 诊断：handler 在 vCPU 线程上的用时（读、写各一组），按这些上界（us）分桶，末桶是其余。客体那颗
/// vCPU 在这段时间里停着，所以要看有没有卡得久的访问。[`take_serve_times`] 取走。
const SERVE_BOUNDS_US: [u64; 8] = [1, 2, 5, 10, 25, 50, 100, 1000];
static SERVE_TIMES: [[AtomicU64; SERVE_BOUNDS_US.len() + 1]; 2] =
    [const { [const { AtomicU64::new(0) }; SERVE_BOUNDS_US.len() + 1] }; 2];
static SERVE_MAX_NS: [AtomicU64; 2] = [const { AtomicU64::new(0) }; 2];
/// pulse 是否已就位（install 置、uninstall 清）。
static PULSE_ARMED: AtomicBool = AtomicBool::new(false);
/// pulse 的 0→1 两步串行。
static PULSE_LOCK: Mutex<()> = Mutex::new(());
/// 上次 pulse 读到的 route0 状态（类型 | 屏蔽 << 8）；变化时记一行（初值 u32::MAX 使首次必记）。
static LAST_ROUTE: AtomicU32 = AtomicU32::new(u32::MAX);

/// vmx 经命令表 +0 调来的处理函数：客体 `in eax,dx` 同步到此，在当前 vCPU 线程上执行。
///
/// # Safety
/// 由 vmx 的 backdoor 分派调用，`client` 是我们写进表项的 [`Context`] 指针。
unsafe extern "C" fn handler(client: *mut c_void) -> u32 {
    INFLIGHT.fetch_add(1, Acquire);
    let started = Instant::now();
    // SAFETY: client 是 install 写入的、drain 完才释放的 Context。
    let (ret, op) = unsafe { service(client) };
    if let Some(i) = match op {
        OP_READ => Some(0),
        OP_WRITE => Some(1),
        _ => None,
    } {
        let ns = started.elapsed().as_nanos() as u64;
        let bucket = SERVE_BOUNDS_US.iter().position(|&b| ns < b * 1000).unwrap_or(SERVE_BOUNDS_US.len());
        SERVE_TIMES[i][bucket].fetch_add(1, Relaxed);
        SERVE_MAX_NS[i].fetch_max(ns, Relaxed);
    }
    INFLIGHT.fetch_sub(1, Release);
    ret
}

/// 上次以来 handler 的用时分布（取后清零）；没有就 None。
pub fn take_serve_times() -> Option<String> {
    let mut parts = Vec::new();
    for (i, what) in ["读", "写"].iter().enumerate() {
        let counts: Vec<u64> = SERVE_TIMES[i].iter().map(|c| c.swap(0, Relaxed)).collect();
        let max = SERVE_MAX_NS[i].swap(0, Relaxed);
        if counts.iter().all(|&n| n == 0) {
            continue;
        }
        let buckets: Vec<String> = (counts.iter().enumerate())
            .map(|(b, n)| match SERVE_BOUNDS_US.get(b) {
                Some(us) => format!("<{us} {n}"),
                None => format!("≥{} {n}", SERVE_BOUNDS_US[b - 1]),
            })
            .collect();
        parts.push(format!("{what} {}，最长 {:.1}", buckets.join(" "), max as f64 / 1000.0));
    }
    (!parts.is_empty()).then(|| format!("backdoor 在 vCPU 线程上的用时（us）：{}", parts.join("；")))
}

/// 4 字节对齐、在 MSI-X 表以下的寄存器偏移才交给库。
fn register(offset: u32) -> bool {
    offset.is_multiple_of(4) && offset < RVG_GRAPHICS_MSIX_OFFSET
}

/// 返回给客体的 eax 与这次的操作码（op 只供 handler 的计时分类）。
unsafe fn service(client: *mut c_void) -> (u32, u32) {
    let Some(v) = vmx() else {
        return (u32::MAX, u32::MAX);
    };
    // SAFETY: 见 handler。
    let ctx = unsafe { &*(client as *const Context) };
    let op = v.reg(REG_ECX) >> 16;
    let offset = v.reg(REG_EBX);
    let value = v.reg(REG_ESI);
    // 诊断：页字 36 记已服务次数。
    ctx.page.word(36).fetch_add(1, Relaxed);
    let (st, ret) = match op {
        OP_HELLO => (ST_OK, HELLO_REPLY),
        OP_READ => {
            BDOOR_READS.fetch_add(1, Relaxed);
            if register(offset) {
                (ST_OK, ctx.device.mmio_read(offset))
            } else {
                (ST_BADOFF, 0)
            }
        }
        OP_WRITE => {
            BDOOR_WRITES.fetch_add(1, Relaxed);
            if offset == RGFX_REG_STATUS && value == 0 {
                // 写 STATUS=0 会等 GPU 上已提交的工作：不能在 vCPU 线程上做，交复位线程，客体 POLL 等。
                ctx.reset_pending.store(true, Release);
                let _ = ctx.reset_tx.send(());
                (ST_DEFERRED, 0)
            } else if register(offset) {
                ctx.device.mmio_write(offset, value);
                (ST_OK, 0)
            } else {
                (ST_BADOFF, 0)
            }
        }
        OP_POLL => {
            if ctx.reset_pending.load(Acquire) {
                (ST_DEFERRED, 0)
            } else {
                (ST_OK, 0)
            }
        }
        _ => (ST_BADOP, 0),
    };
    v.set_reg(REG_EBX, STATUS_PREFIX | st);
    (ret, op)
}

/// 登记 backdoor 快路径并就位 MSI 脉冲；返回的守卫析构时撤销（Remote、核对不过或槽被占时为惰性）。
pub fn install(device: Device, page: Page) -> Backdoor {
    let Some(v) = vmx() else {
        say!("进程内：vmx 内部结构核对不过，backdoor/MSI 停用，退回信箱槽轮询");
        return Backdoor::inert();
    };
    // 表基址核对：命令 0x1E（RPCI MESSAGE）应已登记；我们的 0x2A 应空闲。
    if !v.registered(0x1E) {
        say!("进程内：命令表核对异常（0x1E 未登记），backdoor 停用");
        return Backdoor::inert();
    }
    if v.registered(CMD) || v.handler_set(CMD) {
        say!("进程内：backdoor 命令 {CMD:#x} 已被占用，快路径停用");
        return Backdoor::inert();
    }

    // 复位线程：写 STATUS=0 等 GPU 工作，不占 vCPU 线程。
    let (reset_tx, reset_rx) = mpsc::channel::<()>();
    let ctx = Box::into_raw(Box::new(Context { device, page, reset_tx, reset_pending: AtomicBool::new(false) }));
    // SAFETY: ctx 刚由 Box 泄漏，drain 完在途处理函数后才释放。
    let pending = unsafe { &(*ctx).reset_pending } as *const AtomicBool as usize;
    let worker = thread::spawn(move || {
        for () in reset_rx {
            device.mmio_write(RGFX_REG_STATUS, 0);
            // SAFETY: ctx 在 worker（join 于 Context 释放之前）运行期间有效。
            unsafe { (*(pending as *const AtomicBool)).store(false, Release) };
        }
    });

    // 写表项：名字/clientData/锁/标志先写，处理函数次之，已登记位最后（Release），保证分派看到的
    // 表项要么完整要么未登记。标志 0：不拿全局锁、只许 CPL0、不许 VM86（只有客体内核能调）。
    let e = v.entry(CMD);
    // SAFETY: 表项在 vmx 的 .data（可写）内，按原子写。
    unsafe {
        (*((e + ENT_NAME) as *const AtomicUsize)).store(table_name(e), Relaxed);
        (*((e + ENT_CLIENT) as *const AtomicUsize)).store(ctx as usize, Relaxed);
        (*((e + ENT_LOCK) as *const AtomicUsize)).store(0, Relaxed);
        (*((e + ENT_FLAGS) as *const AtomicU8)).store(0, Relaxed);
        (*((e + ENT_HANDLER) as *const AtomicUsize)).store(handler as *const () as usize, Release);
        (*((e + ENT_REGISTERED) as *const AtomicU8)).store(1, Release);
    }
    PULSE_ARMED.store(true, Release);
    // 向客体广播命令号：客体 nub 读到后把寄存器访问改走此 backdoor，免槽免轮询。
    page.advertise_backdoor(CMD);
    say!("进程内：已登记 backdoor 命令 {CMD:#x}（基址 {:#x}）并向客体广播；借 SVGA 的 MSI 真发中断（客体登记后 pulse 投递）", v.base);
    Backdoor { installed: true, ctx, worker: Some(worker) }
}

/// raise_interrupt 置了待处理位后调：借 SVGA route0 真发一次中断。客体 ReimsSvgaScanout 登记了
/// SVGA 的消息中断（[`expose_svga_msi`] 让它有），route0 即为 APIC MSI：电平 0→1 由 vmx 同步投递
/// 一次并踢目标 vCPU（先置 0，置 1 时才投；并发脉冲在 PULSE_LOCK 上串行，各投一次）。屏蔽着（客体
/// 关了总线主控）时 vmx 只记待处理、解屏蔽时补投。未就位、设备未建或 route0 不是 APIC MSI 时 no-op。
pub fn pulse() {
    if !PULSE_ARMED.load(Acquire) {
        return;
    }
    let Some(v) = vmx() else {
        return;
    };
    // SAFETY: svga_dev_ptr 指向存 SVGA 设备指针的位置；对齐 8 字节，按易失读。
    let dev = unsafe { std::ptr::read_volatile(v.svga_dev_ptr as *const usize) };
    if dev == 0 {
        return;
    }
    let route0 = dev + SVGA_ROUTE0;
    // SAFETY: route0 在 SVGA 设备结构内；类型是普通 u32，屏蔽是字节。
    let (ty, masked) = unsafe {
        (
            std::ptr::read_volatile((route0 + ROUTE_TYPE) as *const u32),
            std::ptr::read_volatile((route0 + ROUTE_MASKED) as *const u8),
        )
    };
    let _g = PULSE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    // 状态变化时记一行，便于看客体把 SVGA 中断配成了什么。
    let state = ty | u32::from(masked != 0) << 8;
    if LAST_ROUTE.swap(state, Relaxed) != state {
        say!(
            "进程内：SVGA route0 中断类型 = {ty}{}（2 APIC MSI 才投递；0 INTx，1 非 APIC MSI，4 未配）",
            if masked != 0 { "，屏蔽中" } else { "" }
        );
        if mailbox::SPIN_AUTO.load(Relaxed) {
            let spin = if ty == ROUTE_TYPE_APIC_MSI && masked == 0 { 0 } else { mailbox::SPIN_DEFAULT };
            if mailbox::SPIN_US.swap(spin, Relaxed) != spin {
                say!("进程内：客体取走中断后自旋改为 {spin} us（{}）", if spin == 0 { "MSI 投递中，中断即叫醒客体" } else { "没有 MSI 投递" });
            }
        }
    }
    if ty == ROUTE_TYPE_APIC_MSI {
        v.level(route0, 0);
        v.level(route0, 1);
    }
}

/// [`install`] 的守卫：析构时撤命令、停 MSI、drain 在途处理函数、停复位线程。
pub struct Backdoor {
    installed: bool,
    ctx: *mut Context,
    worker: Option<JoinHandle<()>>,
}

impl Backdoor {
    fn inert() -> Self {
        Backdoor { installed: false, ctx: std::ptr::null_mut(), worker: None }
    }
}

impl Drop for Backdoor {
    fn drop(&mut self) {
        if !self.installed {
            return;
        }
        // 先撤回广播：客体下次访问即退回槽协议（赶在撤命令之前，缩小竞态窗口）。
        // SAFETY: ctx 由 install 泄漏，本函数末尾才释放，此刻仍有效。
        unsafe { (*self.ctx).page.retract_backdoor() };
        let v = vmx().expect("installed 即已定位");
        // 先停新分派：撤已登记位与处理函数（Release），此后客体的命令 0x2A 得到 0xFFFFFFFF，退回信箱槽。
        let e = v.entry(CMD);
        // SAFETY: 表项在映像内。
        unsafe {
            (*((e + ENT_REGISTERED) as *const AtomicU8)).store(0, Release);
            (*((e + ENT_HANDLER) as *const AtomicUsize)).store(0, Release);
        }
        PULSE_ARMED.store(false, Release);
        // 等在途处理函数退出（都很快：阻塞的 STATUS=0 已甩给复位线程）。
        crate::serve::stage("撤 backdoor：等在途处理函数");
        while INFLIGHT.load(Acquire) != 0 {
            thread::yield_now();
        }
        // SAFETY: clientData 此刻无人再读。名字留在表项里（UCRT 堆上的副本，由表持有，见 table_name）。
        unsafe { (*((e + ENT_CLIENT) as *const AtomicUsize)).store(0, Relaxed) };
        // 释放 Context（关掉复位通道 → 复位线程收尾退出），等它停。
        // SAFETY: ctx 由 install 的 Box 泄漏而来，只在此释放一次；已无处理函数在用。
        unsafe { drop(Box::from_raw(self.ctx)) };
        crate::serve::stage("撤 backdoor：等复位线程（STATUS=0 在等 GPU）");
        if let Some(w) = self.worker.take() {
            let _ = w.join();
        }
    }
}

// Backdoor 持裸指针，但只在建它的线程里析构；worker 的同步见各字段。
// SAFETY: ctx 的释放与 worker 的 join 都在 Drop 里串行完成。
unsafe impl Send for Backdoor {}

/// 库静默、设备已撤的信号：exit 钩子据此放行（见 [`hook_exits`]）。
pub static QUIESCED: AtomicBool = AtomicBool::new(false);

/// 服务线程在库静默后调：放行 exit 钩子。
pub fn mark_quiesced() {
    QUIESCED.store(true, Release);
}

/// 中和 vmx 的"第三方时钟频率"保护。vmx 起步时（sub_1400A2260 经 sub_140354F70，"TrapAPI_Trap"）把 kernel32 与
/// winmm 的 timeBeginPeriod / timeEndPeriod 都接到自己的两个包装上（bora\vmx\main\hostWin32.c）：
/// - begin（sub_1400A3080）按 1000/period 记进第三方那格，已有值再设就 PANIC（"Third party host clock
///   rate has already been set."，见 evidence/2026-12-24/in-process-transport/phaseA-crash.txt）。
///   NVIDIA 驱动初始化设备时会调 timeBeginPeriod，vmx 于是自崩。
/// - end（sub_1400A30C0）清那格、重算分辨率。两者都先锁 qword_140EE1388；vmx 关机拆定时器模块
///   （sub_1400A18E0）时释放这把锁并清零，之后再调 end 就在锁里读空指针（+0x68）访问违例。我们在 vmx
///   exit 之后才释放设备，NVIDIA 驱动拆设备时调 timeEndPeriod 正撞上（有进程级未处理异常过滤器时就停在那，
///   如 SocksCapEx 的弹框）。
///
/// 把两个包装的入口改成 `xor eax,eax; ret`：对所有调用者静默返回成功（TIMERR_NOERROR），不记录、不锁、不
/// PANIC；vmx 自己按需设的分辨率照旧（它调原函数走另存的跳板，不经入口）。
///
/// 包装在哪从那几个 API 的入口读出来，不靠 vmx 的版本：vmx 在入口写一条 `jmp [rip+disp]`（FF 25，
/// sub_140354B90，"InsertJumpStub64"），目标落在主映像里的就是包装。认不出的构建（VMware 升级后，
/// [`resolve`] 停用快路径）上也得有这一步，否则有 NVIDIA 显卡的宿主一建设备虚拟机就崩（见
/// evidence/2026-12-30/unknown-vmx-build）。vmx 装上跳转后不再拆；每次建设备之前调，已中和的不重复。
pub fn defuse_clock_guard() {
    const RETURN_OK: [u8; 3] = [0x33, 0xC0, 0xC3]; // xor eax,eax; ret
    let mut found = false;
    // SAFETY: 主映像与这两个系统 DLL 在进程存活期一直映射；API 入口是代码，FF 25 后面 4 字节的位移与它指向的
    // 8 字节地址都可读；目标落在主映像里才当作函数入口读、改。
    unsafe {
        let exe = GetModuleHandleW(std::ptr::null()) as usize;
        let nt = exe + *((exe + 0x3C) as *const u32) as usize;
        let image = exe..exe + *((nt + 0x50) as *const u32) as usize;
        for module in [w!("kernel32.dll"), w!("winmm.dll")] {
            let module = GetModuleHandleW(module);
            for api in [c"timeBeginPeriod", c"timeEndPeriod"] {
                let Some(entry) = GetProcAddress(module, api.as_ptr().cast()) else { continue };
                let entry = entry as usize;
                if *(entry as *const [u8; 2]) != [0xFF, 0x25] {
                    continue;
                }
                let disp = ((entry + 2) as *const i32).read_unaligned() as isize;
                let wrapper = ((entry + 6).wrapping_add_signed(disp) as *const usize).read_unaligned();
                if !image.contains(&wrapper) {
                    continue;
                }
                found = true;
                if *(wrapper as *const [u8; 3]) != RETURN_OK && patch_image(wrapper, &RETURN_OK) {
                    say!("进程内：已中和 vmx 的 {} 包装（@ {wrapper:#x} → 直接返回成功）", api.to_string_lossy());
                }
            }
        }
    }
    if !found {
        say!("进程内：没找到 vmx 的 timeBeginPeriod/timeEndPeriod 包装，未中和（NVIDIA 显卡上建设备可能 PANIC）");
    }
}

/// 改本进程主映像里一段只读字节（代码或 .rdata）：放开保护、写、复原、刷指令缓存。返回是否写成。落在同一个
/// 8 字节对齐字里的改动一次写成，vmx 已在跑时别的线程取到的不是旧的就是新的。
///
/// # Safety
/// `at..at+bytes.len()` 在主映像内；改的时候没有线程正执行到这几个字节中间。
unsafe fn patch_image(at: usize, bytes: &[u8]) -> bool {
    let mut old: PAGE_PROTECTION_FLAGS = 0;
    // SAFETY: 见函数契约。
    unsafe {
        if VirtualProtect(at as *mut c_void, bytes.len(), PAGE_EXECUTE_READWRITE, &mut old) == 0 {
            say!("进程内：改 vmx 映像 @ {at:#x} 的保护失败：{}", std::io::Error::last_os_error());
            return false;
        }
        let word = at & !7;
        if at + bytes.len() <= word + 8 {
            let word = &*(word as *const AtomicU64);
            let mut new = word.load(Relaxed).to_ne_bytes();
            new[at & 7..][..bytes.len()].copy_from_slice(bytes);
            word.store(u64::from_ne_bytes(new), Release);
        } else {
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), at as *mut u8, bytes.len());
        }
        let mut discard: PAGE_PROTECTION_FLAGS = 0;
        VirtualProtect(at as *mut c_void, bytes.len(), old, &mut discard);
        FlushInstructionCache(GetCurrentProcess(), at as *const c_void, bytes.len());
    }
    true
}

/// [`hook_svga_pci_reset`] 用：原 PCI 复位项、配置空间结构与其访问函数的地址（expose_svga_msi 填）。
static ORIG_SVGA_PCI_RESET: AtomicUsize = AtomicUsize::new(0);
static SVGA_CFG: AtomicUsize = AtomicUsize::new(0);
static SVGA_CFG_ACCESS: AtomicUsize = AtomicUsize::new(0);

/// 让 SVGA II 也呈现 MSI 能力，好让客体登记消息中断、[`pulse`] 同步投递。只在进程内、vmx 建 SVGA
/// 设备之前调（reims_vmx_start 里：vmx-loader 在 vmx 入口钩子里调它，此时 vmx 代码还没跑）。
///
/// 改 sub_140509530 两处共 4 字节（[`RVA_SVGA_CFG_MSI`]）：+0x17 的 jnz 换成 2 字节 NOP，于是对类型 2
/// 也走"建 MSI"那支——vmx 自己把上一个能力（AF，0x44）的 next 指向下一个空位（0x4C）、记下偏移、建一个
/// 64 位地址、1 个向量的 MSI 能力；+0x2A 换成 `jmp +0x37`，跳过建 MSI-X（它的表在 BAR0，SVGA II 的
/// BAR0 是 I/O 口，放不下）直接去清零 MSI-X。于是能力链为 0x40 厂商 → 0x44 AF → 0x4C MSI。其余全是
/// vmx 现成的通用 MSI 仿真：配置空间访问见偏移非零就把 0x4C..0x64 交给 MSI 处理，客体使能 MSI 即把
/// route0 改成 APIC MSI（屏蔽与否按当时命令寄存器的总线主控位）。
///
/// 另把 SVGA 异步操作表的 PCI 复位项换成 [`hook_svga_pci_reset`]：SVGA II 的复位只清命令寄存器与 BAR、
/// 不碰 MSI（类型 2 的命令寄存器写也不重算 MSI 路由），不补这一步，客体重启后 route0 会带着上次开机的
/// 向量。
///
/// 不进检查点：挂起/快照恢复后 MSI 回到未使能，客体的唤醒退回计时器（进程内本就不支持挂起）。
/// 核对不过或起晚了（配置空间已初始化：挂不上入口、退而在线程里起时才可能）就不动，客体见不到 MSI，
/// 唤醒同样退回计时器。
pub fn expose_svga_msi() {
    let Some(v) = vmx() else {
        say!("进程内：vmx 内部结构核对不过，不改 SVGA 配置空间（客体见不到 MSI）");
        return;
    };
    let at = v.base + RVA_SVGA_CFG_MSI;
    let cfg = v.base + RVA_SVGA_CFG;
    let access = v.base + RVA_SVGA_CFG_ACCESS;
    let slot = v.base + RVA_SVGA_OPS + SVGA_OP_PCI_RESET * 8;
    let reset = v.base + RVA_SVGA_PCI_RESET;
    // SAFETY: 以下地址都在主映像内（已按构建时间戳核对），按字节核对后才改。
    unsafe {
        if !sig_ok(at, SIG_SVGA_CFG_MSI) || !sig_ok(access, SIG_SVGA_CFG_ACCESS) {
            say!("进程内：SVGA 配置空间初始化或访问函数核对不过，不改（客体见不到 MSI）");
            return;
        }
        // PCI 复位项应是 jmp rel32 到配置空间复位。
        let target = (reset as isize + 5 + *((reset + 1) as *const i32) as isize) as usize;
        if *(slot as *const usize) != reset
            || *(reset as *const u8) != 0xE9
            || target != v.base + RVA_SVGA_PCI_RESET_TARGET
        {
            say!("进程内：SVGA 异步操作表的 PCI 复位项核对不过，不改（客体见不到 MSI）");
            return;
        }
        if *(cfg as *const u16) != 0 {
            say!("进程内：SVGA 配置空间已初始化（起晚了），本次开机不呈现 MSI");
            return;
        }
        ORIG_SVGA_PCI_RESET.store(reset, Release);
        SVGA_CFG.store(cfg, Release);
        SVGA_CFG_ACCESS.store(access, Release);
        // 复位钩子先就位，再改初始化：此刻 vmx 代码还没跑（入口钩子里），无人执行或读这几处。
        let hook = hook_svga_pci_reset as *const () as usize;
        if !patch_image(slot, &hook.to_ne_bytes()) {
            return;
        }
        if !patch_image(at + SVGA_CFG_MSI_JNZ, &[0x66, 0x90])
            || !patch_image(at + SVGA_CFG_MSI_TAIL, &[0xEB, (SIG_SVGA_CFG_MSI.len() - 9 - SVGA_CFG_MSI_TAIL - 2) as u8])
        {
            return;
        }
    }
    say!("进程内：已让 SVGA II 呈现 MSI 能力（配置空间初始化 @ {at:#x} 改两处，复位钩子 @ {slot:#x}）");
}

/// 换进 SVGA 异步操作表的 PCI 复位项：照常复位后把 MSI 控制字写 0（使能与多向量位清零），vmx 随即
/// 把 route0 改回 INTx；客体下次开机再登记时重配地址/数据并使能。
///
/// # Safety
/// 由 vmx 的 SVGA 异步操作分派调用（sub_140420E80），`arg` 原样转给原复位项。
unsafe extern "C" fn hook_svga_pci_reset(arg: *mut c_void) -> usize {
    // SAFETY: 原项地址由 expose_svga_msi 核对后保存（换表项之前）。
    let orig: unsafe extern "C" fn(*mut c_void) -> usize =
        unsafe { std::mem::transmute(ORIG_SVGA_PCI_RESET.load(Acquire)) };
    let ret = unsafe { orig(arg) };
    let cfg = SVGA_CFG.load(Acquire);
    // SAFETY: cfg 是映像内的静态配置空间结构。
    let off = unsafe { *((cfg + CFG_MSI_OFFSET) as *const u8) };
    if off != 0 {
        // 同原复位项的做法：经访问函数写，vmx 自己更新 MSI 状态与 route0。
        // SAFETY: 访问函数签名已核；在复位项的上下文里调，与原复位项写命令寄存器同。
        let f: unsafe extern "C" fn(u32, u32, *mut u32) =
            unsafe { std::mem::transmute(SVGA_CFG_ACCESS.load(Acquire)) };
        let mut zero = 0u32;
        unsafe { f(u32::from(off), CFG_WRITE, &mut zero) };
        say!("进程内：SVGA PCI 复位：已清 MSI 使能（偏移 {off:#x}），route0 回 INTx 直到客体重新登记");
    }
    ret
}

fn on_exit(via: &str) {
    crate::serve::STOP.store(true, Relaxed);
    say!("进程内：vmx 经 {via} 退出，已令服务停、等库撤设备静默（至多 12 s）…");
    let t0 = Instant::now();
    let deadline = t0 + Duration::from_secs(12);
    while !QUIESCED.load(Acquire) && Instant::now() < deadline {
        thread::sleep(Duration::from_millis(5));
    }
    if QUIESCED.load(Acquire) {
        say!("进程内：库已静默（{:.3} s），放行 vmx 退出", t0.elapsed().as_secs_f64());
    } else {
        say!(
            "进程内：等静默超时（12 s 未完成，服务线程停在：{}），仍放行退出——拆进程时可能在 NVIDIA 驱动里崩",
            crate::serve::current_stage()
        );
    }
}

static ORIG_EXIT: AtomicUsize = AtomicUsize::new(0);
static ORIG_UEXIT: AtomicUsize = AtomicUsize::new(0);
static ORIG_EXITPROCESS: AtomicUsize = AtomicUsize::new(0);

unsafe extern "C" fn hook_exit(code: i32) -> ! {
    on_exit("exit");
    // SAFETY: 原函数地址由 hook_exits 保存。
    let f: unsafe extern "C" fn(i32) -> ! = unsafe { std::mem::transmute(ORIG_EXIT.load(Acquire)) };
    unsafe { f(code) }
}

unsafe extern "C" fn hook_uexit(code: i32) -> ! {
    on_exit("_exit");
    // SAFETY: 同上。
    let f: unsafe extern "C" fn(i32) -> ! = unsafe { std::mem::transmute(ORIG_UEXIT.load(Acquire)) };
    unsafe { f(code) }
}

unsafe extern "system" fn hook_exitprocess(code: u32) -> ! {
    on_exit("ExitProcess");
    // SAFETY: 同上。
    let f: unsafe extern "system" fn(u32) -> ! = unsafe { std::mem::transmute(ORIG_EXITPROCESS.load(Acquire)) };
    unsafe { f(code) }
}

/// 在 vmx 主映像的导入表挂 exit/_exit/ExitProcess，使退出前先停服务、等库静默。可重复调（已挂过即跳）。
pub fn hook_exits() {
    // SAFETY: 遍历本进程主映像的 PE 导入表，改写命中项的 IAT 槽（先 VirtualProtect 可写）。
    unsafe {
        let base = GetModuleHandleW(std::ptr::null()) as usize;
        if base == 0 {
            say!("进程内：取不到主映像基址，exit 钩子未挂");
            return;
        }
        let e_lfanew = *((base + 0x3C) as *const u32) as usize;
        let nt = base + e_lfanew;
        if *(nt as *const u32) != 0x0000_4550 {
            return;
        }
        // 导入目录 = 数据目录项 1（可选头 @ nt+0x18，数据目录 @ 可选头+0x70）。
        let import_rva = *((nt + 0x18 + 0x70 + 8) as *const u32) as usize;
        if import_rva == 0 {
            return;
        }
        let mut hooked = 0;
        let mut desc = base + import_rva;
        loop {
            let oft = *((desc) as *const u32) as usize; // INT（名字表，从不被绑定）
            let name_rva = *((desc + 12) as *const u32) as usize;
            let ft = *((desc + 16) as *const u32) as usize; // IAT（要改写的槽）
            if name_rva == 0 && oft == 0 && ft == 0 {
                break;
            }
            if oft != 0 && ft != 0 {
                let mut i = 0;
                loop {
                    let int = *((base + oft + i * 8) as *const u64);
                    if int == 0 {
                        break;
                    }
                    // 最高位 0 才是按名字导入：名字在 base+int+2（跳过 Hint u16）。
                    if int >> 63 == 0 {
                        let sym = base + int as usize + 2;
                        let slot = base + ft + i * 8;
                        if hook_one(sym, slot) == Some(true) {
                            hooked += 1;
                        }
                    }
                    i += 1;
                }
            }
            desc += 20;
        }
        say!("进程内：已挂 {hooked} 个退出入口（exit/_exit/ExitProcess）");
    }
}

/// `sym` 是按名字导入的符号名（C 串），`slot` 是对应 IAT 槽。命中要挂的名字就改写并存原值，返回
/// Some(true)；命中但已挂过返回 Some(false)；不命中返回 None。
///
/// # Safety
/// `sym` 指向可读 C 串，`slot` 指向主映像 IAT 内一个 8 字节指针。
unsafe fn hook_one(sym: usize, slot: usize) -> Option<bool> {
    // SAFETY: 调用者保证 sym 可读。
    let name = unsafe { cstr(sym) };
    let (orig_store, hook): (&AtomicUsize, usize) = match name {
        b"exit" => (&ORIG_EXIT, hook_exit as *const () as usize),
        b"_exit" | b"_Exit" => (&ORIG_UEXIT, hook_uexit as *const () as usize),
        b"ExitProcess" => (&ORIG_EXITPROCESS, hook_exitprocess as *const () as usize),
        _ => return None,
    };
    // SAFETY: slot 指向 IAT 内 8 字节指针。
    let cur = unsafe { *(slot as *const usize) };
    if cur == hook {
        return Some(false); // 已挂
    }
    orig_store.store(cur, Release);
    let mut old: PAGE_PROTECTION_FLAGS = 0;
    // SAFETY: 改这一个指针前把它所在页改可写，写完复原。
    unsafe {
        if VirtualProtect(slot as *mut c_void, 8, PAGE_EXECUTE_READWRITE, &mut old) == 0 {
            return None;
        }
        *(slot as *mut usize) = hook;
        let mut discard: PAGE_PROTECTION_FLAGS = 0;
        VirtualProtect(slot as *mut c_void, 8, old, &mut discard);
    }
    Some(true)
}

/// 读以 NUL 结尾的 C 串（截断到 64 字节，够放这些符号名）。
///
/// # Safety
/// `at` 指向可读、含 NUL 的内存。
unsafe fn cstr(at: usize) -> &'static [u8] {
    let mut len = 0;
    // SAFETY: 调用者保证可读且有 NUL。
    while len < 64 && unsafe { *((at + len) as *const u8) } != 0 {
        len += 1;
    }
    // SAFETY: at..at+len 可读。
    unsafe { std::slice::from_raw_parts(at as *const u8, len) }
}
