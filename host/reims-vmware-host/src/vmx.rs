//! 进程内后端用到的 vmware-vmx.exe 内部结构：VMware backdoor 命令表、vCPU 寄存器、中断路由、退出。
//! 逆向见 evidence/2026-12-24/in-process-transport/vmx-re.txt（26.5.0 build 25993741）。
//!
//! 本机 vmx 被 unlocker 改过，所以不认哈希：按"已知构建的 RVA + 逐处核对字节"定位（[`resolve`]），
//! 核对不过就整体停用（install/pulse 变 no-op，退回信箱槽轮询）。启用时：
//! - [`install`] 把命令 0x2A 登记进 vmx 的命令表：客体执行 `in eax,dx`（端口 0x5658、魔数 0x564D5868、
//!   ecx 低 16 位 = 0x2A）即同步进 [`handler`]，在当前 vCPU 线程上读客体寄存器、直接读写 Reims 设备的
//!   MMIO，把答案写回寄存器。一次 doorbell 往返不再跨进程、不再轮询。
//! - [`pulse`] 借 SVGA 设备的 MSI 路由（客体 ReimsSvgaScanout 启用 MSI 后 route0 变类型 2）给客体真发
//!   一次中断：raise_interrupt 在置了待处理位后调它。客体没启用 MSI（route0 非类型 2）时它 no-op。
//! - [`hook_exits`] 在 vmx 的导入表挂 exit/_exit/ExitProcess：vmx 退出前先停服务、等库撤设备静默，免得
//!   带着活设备拆进程在 NVIDIA 驱动里崩。

use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicU32, AtomicU64, AtomicUsize, Ordering::*};
use std::sync::{Mutex, OnceLock};
use std::sync::mpsc;
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
use windows_sys::Win32::System::Memory::{PAGE_EXECUTE_READWRITE, PAGE_PROTECTION_FLAGS, VirtualProtect};
use windows_sys::Win32::System::Threading::GetCurrentProcess;

#[link(name = "kernel32")]
unsafe extern "system" {
    fn FlushInstructionCache(process: *mut c_void, base: *const c_void, size: usize) -> i32;
}

use crate::mailbox::Page;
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
/// 原始 SizeOfImage。注入导入表时我们自己会把它撑大（blob 落在正好 == 本值的 RVA 处，见
/// vmx-launcher 的 InjectImportDll），故 resolve 只把它当下限核对，精确构建身份靠时间戳 + 字节签名。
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
/// vmx 给客体进程装的 timeBeginPeriod 包装（bora\vmx\main\hostWin32.c）：记录"第三方时钟频率"，
/// 同类再设一次就 PANIC。进程内后端建设备前把它中和（见 [`defuse_clock_guard`]）。
const RVA_CLOCK_GUARD: usize = 0xA3080;

const TABLE_ENTRY: usize = 0x28;
const ENT_HANDLER: usize = 0x00;
const ENT_NAME: usize = 0x08;
const ENT_CLIENT: usize = 0x10;
const ENT_LOCK: usize = 0x18;
const ENT_REGISTERED: usize = 0x20;
const ENT_FLAGS: usize = 0x21;
/// SVGA 设备结构里中断路由数组的偏移；route0 的类型在 +4（2 = APIC MSI 才投递）。
const SVGA_ROUTE0: usize = 0x830;
const ROUTE_TYPE: usize = 0x04;
const ROUTE_TYPE_APIC_MSI: u32 = 2;

/// 登记用的命令名（登记时 vmx 会复制，但我们直接写表项，故须在进程存活期一直有效）。
static NAME: &[u8] = b"reimsVgpu\0";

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
/// sub_1400A3080 入口（唯一命中）：sub rsp,28h; xor edx,edx; mov eax,3E8h; div ecx; xor r8d,r8d;
/// mov ecx,2; mov edx,eax; call …（1000/period 换算频率、按 cmd=2 记录）。
const SIG_CLOCK_GUARD: Sig = &[
    0x48, 0x83, 0xEC, 0x28, 0x33, 0xD2, 0xB8, 0xE8, 0x03, 0x00, 0x00, 0xF7, 0xF1, 0x45, 0x33, 0xC0, 0xB9, 0x02, 0x00,
    0x00, 0x00, 0x8B, 0xD0, 0xE8,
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
        // SizeOfImage 只当下限（我们注入导入表会把它撑大），精确身份靠时间戳 + 字节签名。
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
        if soi < SIZE_OF_IMAGE {
            say!("进程内：vmx 映像偏小（SizeOfImage {soi:#x} < {SIZE_OF_IMAGE:#x}）");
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
/// pulse 是否已就位（install 置、uninstall 清）。
static PULSE_ARMED: AtomicBool = AtomicBool::new(false);
/// pulse 的 0→1 两步串行。
static PULSE_LOCK: Mutex<()> = Mutex::new(());

/// vmx 经命令表 +0 调来的处理函数：客体 `in eax,dx` 同步到此，在当前 vCPU 线程上执行。
///
/// # Safety
/// 由 vmx 的 backdoor 分派调用，`client` 是我们写进表项的 [`Context`] 指针。
unsafe extern "C" fn handler(client: *mut c_void) -> u32 {
    INFLIGHT.fetch_add(1, Acquire);
    // SAFETY: client 是 install 写入的、drain 完才释放的 Context。
    let ret = unsafe { service(client) };
    INFLIGHT.fetch_sub(1, Release);
    ret
}

/// 4 字节对齐、在 MSI-X 表以下的寄存器偏移才交给库。
fn register(offset: u32) -> bool {
    offset.is_multiple_of(4) && offset < RVG_GRAPHICS_MSIX_OFFSET
}

unsafe fn service(client: *mut c_void) -> u32 {
    let Some(v) = vmx() else {
        return u32::MAX;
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
    ret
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
        (*((e + ENT_NAME) as *const AtomicUsize)).store(NAME.as_ptr() as usize, Relaxed);
        (*((e + ENT_CLIENT) as *const AtomicUsize)).store(ctx as usize, Relaxed);
        (*((e + ENT_LOCK) as *const AtomicUsize)).store(0, Relaxed);
        (*((e + ENT_FLAGS) as *const AtomicU8)).store(0, Relaxed);
        (*((e + ENT_HANDLER) as *const AtomicUsize)).store(handler as *const () as usize, Release);
        (*((e + ENT_REGISTERED) as *const AtomicU8)).store(1, Release);
    }
    PULSE_ARMED.store(true, Release);
    // 向客体广播命令号：客体 nub 读到后把寄存器访问改走此 backdoor，免槽免轮询。
    page.advertise_backdoor(CMD);
    say!("进程内：已登记 backdoor 命令 {CMD:#x}（基址 {:#x}）并向客体广播；SVGA 中断线待客体启用 MSI 后借用", v.base);
    Backdoor { installed: true, ctx, worker: Some(worker) }
}

/// raise_interrupt 置了待处理位后调：客体已启用 SVGA MSI（route0 类型 2）时借它真发一次中断。
/// 未就位或客体仍轮询时 no-op。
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
    // SAFETY: route0 在 SVGA 设备结构内；类型是普通 u32。
    let ty = unsafe { std::ptr::read_volatile((route0 + ROUTE_TYPE) as *const u32) };
    if ty != ROUTE_TYPE_APIC_MSI {
        return;
    }
    let _g = PULSE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    // 电平 0→1 才投递一次 MSI：先置 0 再置 1。
    v.level(route0, 0);
    v.level(route0, 1);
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
        while INFLIGHT.load(Acquire) != 0 {
            thread::yield_now();
        }
        // SAFETY: 余下字段此刻无人再读。
        unsafe {
            (*((e + ENT_CLIENT) as *const AtomicUsize)).store(0, Relaxed);
            (*((e + ENT_NAME) as *const AtomicUsize)).store(0, Relaxed);
        }
        // 释放 Context（关掉复位通道 → 复位线程收尾退出），等它停。
        // SAFETY: ctx 由 install 的 Box 泄漏而来，只在此释放一次；已无处理函数在用。
        unsafe { drop(Box::from_raw(self.ctx)) };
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

/// 中和 vmx 的"第三方时钟频率"PANIC。vmx 把客体进程的 timeBeginPeriod 换成一个包装
/// （sub_1400A3080，bora\vmx\main\hostWin32.c）：它记录第三方设的定时器频率，同类再设一次就
/// PANIC（"Third party host clock rate has already been set."，见 evidence/2026-12-24/
/// in-process-transport/phaseA-crash.txt）。NVIDIA 驱动初始化设备时会调 timeBeginPeriod，vmx 于是
/// 自崩。进程内后端在建设备前把这个包装入口改成 `xor eax,eax; ret`：timeBeginPeriod 对所有调用者
/// 静默返回成功、不记录不 PANIC（vmx 起步时设的分辨率仍在，不受影响）。核对不过就不动（可能仍 PANIC，
/// 但不会误伤别的构建）。只在进程内调（inproc）。
pub fn defuse_clock_guard() {
    // SAFETY: 遍历/改写本进程主映像（vmware-vmx.exe）的一处代码，改前核对字节、改时放开保护。
    unsafe {
        let base = GetModuleHandleW(std::ptr::null()) as usize;
        if base == 0 {
            return;
        }
        let at = base + RVA_CLOCK_GUARD;
        if !sig_ok(at, SIG_CLOCK_GUARD) {
            say!("进程内：timeBeginPeriod 包装核对不过，未中和 vmx 的第三方时钟频率保护（建设备可能 PANIC）");
            return;
        }
        let patch = [0x33u8, 0xC0, 0xC3]; // xor eax,eax; ret
        if std::slice::from_raw_parts(at as *const u8, 3) == patch {
            return; // 已中和
        }
        let mut old: PAGE_PROTECTION_FLAGS = 0;
        if VirtualProtect(at as *mut c_void, 3, PAGE_EXECUTE_READWRITE, &mut old) == 0 {
            say!("进程内：改 timeBeginPeriod 包装保护失败：{}", std::io::Error::last_os_error());
            return;
        }
        std::ptr::copy_nonoverlapping(patch.as_ptr(), at as *mut u8, 3);
        let mut discard: PAGE_PROTECTION_FLAGS = 0;
        VirtualProtect(at as *mut c_void, 3, old, &mut discard);
        FlushInstructionCache(GetCurrentProcess(), at as *const c_void, 3);
        say!("进程内：已中和 vmx 的第三方时钟频率 PANIC（timeBeginPeriod 包装 @ {at:#x} → 直接返回成功）");
    }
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
        say!("进程内：等静默超时（12 s 未完成），仍放行退出——拆进程时可能在 NVIDIA 驱动里崩");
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
