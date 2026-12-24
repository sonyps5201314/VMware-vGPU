//! BAR 0 的信箱页：reims-vgpu guest/kext/src/RgfxRegisterMailbox.hpp 协议的宿主一侧。
//!
//! 页内（小端 u32）：0 魔数，4 版本，8 宿主纪元，12 待处理中断位，16 客体魔数，20 客体心跳，
//! 24 客体设备所属的纪元（尚无设备时 0，撤下后 SPENT，WindowServer 先于宿主起来时 LATE），28 宿主心跳，32 客体取走中断后的自旋
//! 时长（us，SPIN_US），64 起 32 个 16 字节槽
//! （state, op, offset, value），0x800 起是 VMware 控制台镜像的块（svga.rs）。客体 FREE→CLAIMED→POSTED，宿主 POSTED→BUSY→DONE，客体取回
//! 答案后 DONE→FREE；客体等 POSTED 超过 2 s 或见魔数撤下会自行收回（POSTED→FREE）。
//!
//! 客体设备只活一个纪元：宿主撤下魔数、换纪元或心跳停 5 s，客体 nub 就像拔出设备那样撤掉它，
//! 驱动都停下后把 24 写成 SPENT。Reims 的客体驱动一次启动只驱动一台设备（它为设备建的状态
//! 活到内核结束），所以此后客体不再发布设备，直到重启时 nub 把 24 清回 0。
//!
//! 客体只在 WindowServer 起来之前等到宿主才发布设备：WindowServer 运行中来了 GPU 就断言退出
//! （登录窗口与桌面都一样，evidence/2026-12-22/hot-add/），所以晚到的宿主见 24 为 LATE，要等客体重启。

use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering::*};
use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

use windows_sys::Win32::System::Threading::{
    CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, CreateWaitableTimerExW, INFINITE, SetWaitableTimer, TIMER_ALL_ACCESS,
    WaitForSingleObject,
};

use crate::guest_ram::Handle;
use crate::rvg::{Device, RGFX_REG_STATUS, RVG_GRAPHICS_MSIX_OFFSET};
use crate::say;

pub const PAGE: u64 = 4096;
const MAGIC: u32 = 0x574D_5652; // "RVMW"
const VERSION: u32 = 1;
const MAGIC_AT: usize = 0;
const VERSION_AT: usize = 4;
const EPOCH_AT: usize = 8;
const PENDING_AT: usize = 12;
const GUEST_MAGIC: u32 = 0x474D_5652; // "RVMG"
const GUEST_AT: usize = 16;
const HEARTBEAT_AT: usize = 20;
const SERVED_AT: usize = 24;
/// 24 处：客体本次启动的设备已撤下，重启前不再发布。
const SPENT: u32 = u32::MAX;
/// 24 处：客体的 WindowServer 先于宿主起来了，本次启动不发布设备。
const LATE: u32 = u32::MAX - 1;
const HOST_BEAT_AT: usize = 28;
const SPIN_AT: usize = 32;
/// 40 处：进程内后端登记了 backdoor 命令时写 `(BACKDOOR_READY << 16) | 命令号`，客体 nub 据此把
/// 寄存器访问改走 VMware backdoor 裸命令（同步进宿主 handler、免槽免轮询）；否则（远程后端、或
/// 核对不过）为 0，客体退回下面的槽协议。见 vmx.rs 的 install/Backdoor 与客体 RgfxRegisterMailbox.hpp。
const BACKDOOR_AT: usize = 40;
const BACKDOOR_READY: u32 = 0x4244; // "BD"
const SLOTS_AT: usize = 64;
const SLOT_SIZE: usize = 16;
const SLOTS: usize = 32;

const POSTED: u32 = 2;
const BUSY: u32 = 3;
const DONE: u32 = 4;
const OP_READ: u32 = 0;
const OP_WRITE: u32 = 1;

/// 有活动后先自旋这么久，再让出到 YIELD_FOR，之后每 IDLE_WAIT 查一次。
const SPIN_FOR: Duration = Duration::from_micros(200);
const YIELD_FOR: Duration = Duration::from_millis(2);
const IDLE_WAIT_100NS: i64 = 5_000;
/// 客体最近一次寄存器访问走的是 backdoor（进程内：vmx.rs 的快路径在 vCPU 线程上同步服务，不经槽）时，
/// 空闲改为每这么久查一次。那时这个循环只剩撤魔数排空、客体重启或撤设备、宿主心跳与自旋字这些不急的事，
/// 按 IDLE_WAIT 查是每秒约 2000 次白醒（实测是 vmx 里上下文切换最多的线程）。客体若又用了槽，第一次请求
/// 最多晚这么久，之后照常自旋、让出、按 IDLE_WAIT 查。同一次开机里与 0.5 ms 交替对照，Metal 往返不变
/// （evidence/2026-12-24/in-process-transport/mirror-rate.txt 之六）。
const BACKDOOR_WAIT_100NS: i64 = 100_000;
/// 停止时先撤下魔数，再把已发出的请求答完这么久。
const DRAIN_FOR: Duration = Duration::from_millis(100);
/// 宿主心跳的步进间隔：客体见它停 5 s 即当宿主已死。
const HOST_BEAT_EVERY: Duration = Duration::from_millis(100);
/// 开头逐条打印的访问数，便于对照客体的启动序列。
const TRACE_FIRST: u64 = 64;

pub static READS: AtomicU64 = AtomicU64::new(0);
pub static WRITES: AtomicU64 = AtomicU64::new(0);
pub static IRQS: AtomicU64 = AtomicU64::new(0);

/// 客体 nub 取走中断后在待处理中断字上自旋多久（us）再睡，0 即不自旋：页的 32 处。客体睡下后
/// 要等它的计时器一跳（约 0.5 ms）才醒，自旋期间宿主再置的中断微秒级就被取走。缺省 500：
/// Metal 空往返 p50 0.49 ms → 51 us，60 fps 的 Aquarium 5000 条时自旋约占客体 0.2 个 CPU
/// （evidence/2026-12-22/wake/）。open 时写进页，之后的改动由 serve 循环写进页。
pub static SPIN_US: AtomicU32 = AtomicU32::new(SPIN_DEFAULT);
pub const SPIN_DEFAULT: u32 = 500;
/// 自旋时长自动定（进程内没给 --spin-us 时）：宿主的脉冲能借 SVGA 的 MSI 真投递时客体不必自旋
/// （中断本身就叫醒它；实测 Metal 空往返自旋 0 与 500 一样，evidence/2026-12-24/in-process-transport/
/// vmx-re.txt 的 Phase D），否则用 SPIN_DEFAULT。vmx.rs 的 pulse 见 route0 变化时改；显式给值或运行中
/// 写自旋文件即关掉。
pub static SPIN_AUTO: AtomicBool = AtomicBool::new(false);

/// 诊断：待处理中断字从 0 置起，到客体 nub 把它取走（清零）用的时间，按这些上界（us）分桶，
/// 末桶是其余。serve 循环每圈看一次，不为它多自旋：循环在让出（有活动后 2 ms 内）时分辨率
/// 足够，在定时等待时最多晚 0.5 ms。客体走 backdoor 时循环按 BACKDOOR_WAIT 查，量不准，不量
/// （TIMING_TAKES）：进程内的中断延迟看客体的 metal_latency。
const TAKE_BOUNDS_US: [u64; 10] = [25, 50, 100, 200, 300, 400, 500, 750, 1000, 2000];
static TAKES: [AtomicU64; TAKE_BOUNDS_US.len() + 1] = [const { AtomicU64::new(0) }; TAKE_BOUNDS_US.len() + 1];
/// 置起的时刻（进程时钟的纳秒 + 1）；0 是没有待取走的。
static RAISED_AT: AtomicU64 = AtomicU64::new(0);
/// serve 循环此刻查得够勤、量取走用时才有意义。
static TIMING_TAKES: AtomicBool = AtomicBool::new(true);

fn clock_ns() -> u64 {
    static START: std::sync::OnceLock<Instant> = std::sync::OnceLock::new();
    START.get_or_init(Instant::now).elapsed().as_nanos() as u64 + 1
}

/// raise_interrupt 刚把待处理中断字从 0 置起。
pub fn raised() {
    if TIMING_TAKES.load(Relaxed) {
        RAISED_AT.store(clock_ns(), Release);
    }
}

/// 客体取走了置起的字就记一笔。
fn note_take(pending: &AtomicU32) {
    let at = RAISED_AT.load(Acquire);
    if at == 0 || pending.load(Acquire) != 0 {
        return;
    }
    if RAISED_AT.compare_exchange(at, 0, AcqRel, Relaxed).is_ok() {
        let us = (clock_ns() - at) / 1000;
        let i = TAKE_BOUNDS_US.iter().position(|&b| us < b).unwrap_or(TAKE_BOUNDS_US.len());
        TAKES[i].fetch_add(1, Relaxed);
    }
}

/// 上次以来的取走用时分布（取后清零）；没有就 None。
pub fn take_times() -> Option<String> {
    let counts: Vec<u64> = TAKES.iter().map(|c| c.swap(0, Relaxed)).collect();
    if counts.iter().all(|&n| n == 0) {
        return None;
    }
    let mut parts = Vec::new();
    for (i, &n) in counts.iter().enumerate() {
        let label = TAKE_BOUNDS_US.get(i).map_or_else(|| format!("≥{}", TAKE_BOUNDS_US[i - 1]), |b| format!("<{b}"));
        parts.push(format!("{label} {n}"));
    }
    Some(format!("中断置起到客体取走（us）：{}", parts.join("，")))
}

/// 客体 RAM 中的信箱页。
#[derive(Clone, Copy)]
pub struct Page(*mut u8);
// SAFETY: 页内只经原子操作访问；页在进程结束前一直映射。
unsafe impl Send for Page {}
unsafe impl Sync for Page {}

impl Page {
    /// # Safety
    /// `base` 指向一页对齐、进程结束前一直映射的可读写内存。
    pub unsafe fn new(base: *mut u8) -> Self {
        Self(base)
    }

    pub(crate) fn word(&self, at: usize) -> &AtomicU32 {
        // SAFETY: at 在页内且 4 字节对齐；页的生存期见 new。
        unsafe { &*(self.0.add(at) as *const AtomicU32) }
    }

    fn slot(&self, i: usize, field: usize) -> &AtomicU32 {
        self.word(SLOTS_AT + i * SLOT_SIZE + field * 4)
    }

    /// raise_interrupt 置位的待处理中断字。
    pub fn pending(&self) -> &AtomicU32 {
        self.word(PENDING_AT)
    }

    /// 只读地等客体 nub 的心跳在客体魔数下跳动：此后才确知固件在本次启动预留了 BAR 所在的
    /// RAM，宿主才可写页、在 BAR 2 建 region。`stop` 时返回 false。
    pub fn wait_for_guest(&self, stop: &AtomicBool) -> bool {
        let mut first: Option<u32> = None;
        let mut told = false;
        while !stop.load(Relaxed) {
            if self.word(GUEST_AT).load(Acquire) == GUEST_MAGIC {
                let beat = self.word(HEARTBEAT_AT).load(Acquire);
                match first {
                    None => first = Some(beat),
                    Some(b) if b != beat => return true,
                    _ => {}
                }
            } else {
                first = None;
            }
            if !told {
                say!("等客体 nub 的心跳（客体未预留 BAR 的 RAM 前，宿主不写任何客体内存）");
                told = true;
            }
            thread::sleep(Duration::from_millis(100));
        }
        false
    }

    /// 接手页：上一个宿主没撤下魔数就死了时先撤下，它取走未答的槽（BUSY）答全 1，像无人应答
    /// 的读；再等客体把上一纪元的设备撤完（24 离开那个纪元）。客体本次启动的设备已撤下（SPENT）
    /// 时等它重启：nub 在新一次启动把 24 清回 0。客体说宿主来晚了（LATE）时同样等它重启。
    pub fn take_over(&self, stop: &AtomicBool) -> TakeOver {
        if self.served() {
            self.close();
            say!("页上留有上一个宿主的魔数（它没能停下）：已撤下");
        }
        for i in 0..SLOTS {
            if self.slot(i, 0).load(Acquire) == BUSY {
                self.answer(i, u32::MAX);
            }
        }
        let mut told = false;
        let mut spent = false;
        loop {
            match self.word(SERVED_AT).load(Acquire) {
                0 if spent => return TakeOver::GuestRestarted,
                0 => return TakeOver::Ready,
                SPENT if !spent => {
                    say!(
                        "客体本次启动的设备已撤下（之前的宿主停了），Reims 的客体驱动一次启动只驱动一台设备：\
                         重启客体后才能再用；等客体重启"
                    );
                    spent = true;
                }
                LATE if !spent => {
                    say!(
                        "客体的 WindowServer 已先于宿主起来：此时加入 GPU 会让它断言退出、丢掉会话，所以客体本次启动\
                         不发布设备。重启客体即可接上（宿主会在客体启动时接上，请保持宿主运行）；等客体重启"
                    );
                    spent = true;
                }
                SPENT | LATE => {}
                epoch if !told => {
                    say!("等客体撤下纪元 {epoch} 的设备");
                    told = true;
                }
                _ => {}
            }
            if stop.load(Relaxed) {
                return TakeOver::Stopped;
            }
            thread::sleep(Duration::from_millis(100));
        }
    }

    /// 开始服务（take_over 之后，客体此时没有设备）：清掉槽与待处理中断，返回新纪元（不为 0，
    /// 与上一个不同）。客体自己的字（16..32）不动。魔数最后写入。
    pub fn open(&self) -> u32 {
        // 只清槽：0x800 起的 SVGA 块归 svga.rs 与客体驱动，客体驱动可能先于宿主写下它的魔数。
        for at in (SLOTS_AT..SLOTS_AT + SLOTS * SLOT_SIZE).step_by(4) {
            self.word(at).store(0, Relaxed);
        }
        self.word(PENDING_AT).store(0, Relaxed);
        self.word(BACKDOOR_AT).store(0, Relaxed);
        let epoch = match self.word(EPOCH_AT).load(Relaxed).wrapping_add(1) {
            0 => 1,
            e => e,
        };
        self.word(VERSION_AT).store(VERSION, Relaxed);
        self.word(EPOCH_AT).store(epoch, Relaxed);
        self.word(SPIN_AT).store(SPIN_US.load(Relaxed), Relaxed);
        self.word(MAGIC_AT).store(MAGIC, Release);
        epoch
    }

    /// 停止服务：之后客体的新访问立即得到全 1，客体 nub 随即撤掉设备。
    pub fn close(&self) {
        self.word(MAGIC_AT).store(0, Release);
    }

    /// 广播 backdoor 命令号：客体 nub 读到后把寄存器访问改走 VMware backdoor 裸命令（进程内后端）。
    /// install 登记好命令后调；撤销见 [`retract_backdoor`]。
    pub fn advertise_backdoor(&self, cmd: u32) {
        self.word(BACKDOOR_AT).store((BACKDOOR_READY << 16) | (cmd & 0xFFFF), Release);
    }

    /// 撤回 backdoor 广播：客体下次访问即退回槽协议。Backdoor 析构时调。
    pub fn retract_backdoor(&self) {
        self.word(BACKDOOR_AT).store(0, Release);
    }

    /// 魔数仍是本宿主写下的：客体 nub 在每次启动时清掉它，所以它消失即客体重启了。
    fn served(&self) -> bool {
        self.word(MAGIC_AT).load(Acquire) == MAGIC
    }

    /// 客体设备所属的纪元，无设备时 0。
    fn guest_epoch(&self) -> u32 {
        self.word(SERVED_AT).load(Acquire)
    }

    fn step_host_beat(&self) {
        self.word(HOST_BEAT_AT).fetch_add(1, Release);
    }

    fn take(&self, i: usize) -> bool {
        let state = self.slot(i, 0);
        state.load(Relaxed) == POSTED && state.compare_exchange(POSTED, BUSY, Acquire, Relaxed).is_ok()
    }

    fn request(&self, i: usize) -> (u32, u32, u32) {
        (self.slot(i, 1).load(Relaxed), self.slot(i, 2).load(Relaxed), self.slot(i, 3).load(Relaxed))
    }

    fn answer(&self, i: usize, value: u32) {
        self.slot(i, 3).store(value, Relaxed);
        self.slot(i, 0).store(DONE, Release);
    }
}

/// 库接受的寄存器偏移：4 字节对齐，在 MSI-X 表以下。
fn register(offset: u32) -> bool {
    offset.is_multiple_of(4) && offset < RVG_GRAPHICS_MSIX_OFFSET
}

fn trace(op: &str, offset: u32, value: u32) {
    if READS.load(Relaxed) + WRITES.load(Relaxed) <= TRACE_FIRST {
        say!("mailbox: {op} {offset:#05x} = {value:#010x}");
    }
}

/// take_over 的结果。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum TakeOver {
    /// 客体此时没有设备，可以开新纪元。
    Ready,
    /// 客体在等待中重启了：BAR 所在 RAM 待新的心跳再确认。
    GuestRestarted,
    /// `stop`。
    Stopped,
}

/// 服务为何结束。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Ended {
    /// `stop`：魔数已撤下，在途请求已答完。
    Stopped,
    /// 客体重启（魔数被 nub 清掉）：设备的状态随之作废，BAR 所在 RAM 待新的心跳再确认。
    GuestRestarted,
    /// 客体撤掉了本纪元的设备（24 从本纪元变为 SPENT，例如它以为宿主已死）：它重启前不再发布。
    GuestWithdrew,
    /// 客体说宿主来晚了（24 为 LATE）：它重启前不发布设备。
    GuestLate,
}

/// 服务信箱页上的纪元 `epoch`，直到 `stop`（撤下魔数并把在途请求答完）、客体重启或客体撤掉
/// 设备。
pub fn serve(page: Page, device: Device, epoch: u32, stop: &AtomicBool) -> Ended {
    let timer = idle_timer();
    thread::scope(|s| {
        // 写 STATUS 为 0 会等 GPU 上已提交的工作：放到自己的线程，免得别的槽等到超时。
        let (resets, queue) = mpsc::channel::<(usize, u32)>();
        s.spawn(move || {
            for (i, offset) in queue {
                device.mmio_write(offset, 0);
                page.answer(i, 0);
            }
        });

        let mut last = Instant::now();
        let mut beat_at = last;
        let mut published = false;
        let mut drain_until: Option<Instant> = None;
        let mut spun = page.word(SPIN_AT).load(Relaxed);
        // 客体最近一次访问走的路：backdoor 计数（只在进程内会涨）比上一圈多了即 backdoor，取到槽请求即槽。
        let backdoor_count = || crate::vmx::BDOOR_READS.load(Relaxed) + crate::vmx::BDOOR_WRITES.load(Relaxed);
        let mut backdoor_seen = backdoor_count();
        let mut via_backdoor = false;
        let mut told_backdoor = false;
        let mut told_slots = false;
        let ended = loop {
            let now = Instant::now();
            match drain_until {
                None if stop.load(Relaxed) => {
                    page.close();
                    drain_until = Some(now + DRAIN_FOR);
                    crate::serve::stage("信箱排空（mailbox::serve 收尾）");
                }
                None if !page.served() => break Ended::GuestRestarted,
                Some(t) if now >= t => break Ended::Stopped,
                _ => {}
            }
            if drain_until.is_none() {
                match page.guest_epoch() {
                    e if e == epoch => published = true,
                    0 | SPENT if published => {
                        page.close();
                        break Ended::GuestWithdrew;
                    }
                    LATE => {
                        page.close();
                        break Ended::GuestLate;
                    }
                    _ => {}
                }
            }
            if now - beat_at >= HOST_BEAT_EVERY {
                page.step_host_beat();
                beat_at = now;
            }
            let spin = SPIN_US.load(Relaxed);
            if spin != spun {
                page.word(SPIN_AT).store(spin, Release);
                spun = spin;
            }
            let backdoor = backdoor_count();
            if backdoor != backdoor_seen {
                backdoor_seen = backdoor;
                if !via_backdoor {
                    via_backdoor = true;
                    TIMING_TAKES.store(false, Relaxed);
                    RAISED_AT.store(0, Relaxed);
                    if !told_backdoor {
                        say!("信箱：客体的寄存器访问走 backdoor，槽空闲时改为每 {} ms 查一次", BACKDOOR_WAIT_100NS / 10_000);
                        told_backdoor = true;
                    }
                }
            }
            if !via_backdoor {
                note_take(page.pending());
            }

            let mut any = false;
            for i in 0..SLOTS {
                if !page.take(i) {
                    continue;
                }
                any = true;
                match page.request(i) {
                    (OP_READ, offset, _) => {
                        let value = if register(offset) { device.mmio_read(offset) } else { 0 };
                        READS.fetch_add(1, Relaxed);
                        trace("read ", offset, value);
                        page.answer(i, value);
                    }
                    (OP_WRITE, offset, value) => {
                        WRITES.fetch_add(1, Relaxed);
                        trace("write", offset, value);
                        if offset == RGFX_REG_STATUS && value == 0 {
                            resets.send((i, offset)).expect("复位线程已结束");
                        } else {
                            if register(offset) {
                                device.mmio_write(offset, value);
                            }
                            page.answer(i, 0);
                        }
                    }
                    (op, offset, _) => {
                        say!("mailbox: 未知操作 {op} @ {offset:#x}");
                        page.answer(i, u32::MAX);
                    }
                }
            }

            if any {
                last = now;
                if via_backdoor {
                    via_backdoor = false;
                    RAISED_AT.store(0, Relaxed);
                    TIMING_TAKES.store(true, Relaxed);
                    if !told_slots {
                        say!("信箱：客体又用了槽：回到有活动后自旋、空闲每 0.5 ms 查");
                        told_slots = true;
                    }
                }
            } else {
                let idle = now - last;
                if idle < SPIN_FOR {
                    std::hint::spin_loop();
                } else if idle < YIELD_FOR {
                    thread::yield_now();
                } else {
                    timer.wait(if via_backdoor { BACKDOOR_WAIT_100NS } else { IDLE_WAIT_100NS });
                }
            }
        };
        TIMING_TAKES.store(true, Relaxed);
        drop(resets);
        crate::serve::stage("等信箱的复位线程（STATUS=0 在等 GPU）");
        ended
    })
}

/// 高精度可等待定时器：空闲时每次等约 0.5 ms（客体走 backdoor 时 10 ms），比 Sleep(1) 的粒度细。
struct IdleTimer(Handle);

fn idle_timer() -> IdleTimer {
    // SAFETY: 普通 Win32 调用；失败时 wait 退化为 sleep。
    let h = unsafe {
        CreateWaitableTimerExW(std::ptr::null(), std::ptr::null(), CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)
    };
    IdleTimer(Handle(h))
}

impl IdleTimer {
    /// 等 `due_100ns`（100 ns 为单位）。
    fn wait(&self, due_100ns: i64) {
        if self.0.0.is_null() {
            thread::sleep(Duration::from_nanos(due_100ns as u64 * 100).max(Duration::from_millis(1)));
            return;
        }
        let due = -due_100ns;
        // SAFETY: 定时器句柄有效；相对时间，无完成例程。
        unsafe {
            SetWaitableTimer(self.0.0, &due, 0, None, std::ptr::null(), 0);
            WaitForSingleObject(self.0.0, INFINITE);
        }
    }
}
