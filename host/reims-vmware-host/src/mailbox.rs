//! BAR 0 的信箱页：reims-vgpu guest/kext/src/RgfxRegisterMailbox.hpp 协议的宿主一侧。
//!
//! 页内（小端 u32）：0 魔数，4 版本，8 宿主纪元，12 待处理中断位，64 起 32 个 16 字节槽
//! （state, op, offset, value）。客体 FREE→CLAIMED→POSTED，宿主 POSTED→BUSY→DONE，客体取回
//! 答案后 DONE→FREE；客体等 POSTED 超过 2 s 会自行收回（POSTED→FREE）。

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
/// 停止时先撤下魔数，再把已发出的请求答完这么久。
const DRAIN_FOR: Duration = Duration::from_millis(100);
/// 开头逐条打印的访问数，便于对照客体的启动序列。
const TRACE_FIRST: u64 = 64;

pub static READS: AtomicU64 = AtomicU64::new(0);
pub static WRITES: AtomicU64 = AtomicU64::new(0);
pub static IRQS: AtomicU64 = AtomicU64::new(0);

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

    fn word(&self, at: usize) -> &AtomicU32 {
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
                println!("等客体 nub 的心跳（客体未预留 BAR 的 RAM 前，宿主不写任何客体内存）");
                told = true;
            }
            thread::sleep(Duration::from_millis(100));
        }
        false
    }

    /// 开始服务：返回新纪元。页尚未被服务过（魔数不对）时整页清零；否则保留客体在途的槽，
    /// 上一个宿主取走未答的（BUSY）答全 1，像无人应答的读。魔数最后写入。
    pub fn open(&self) -> u32 {
        if self.word(MAGIC_AT).load(Acquire) != MAGIC {
            for at in (0..PAGE as usize).step_by(4) {
                self.word(at).store(0, Relaxed);
            }
        } else {
            for i in 0..SLOTS {
                if self.slot(i, 0).load(Acquire) == BUSY {
                    self.slot(i, 3).store(u32::MAX, Relaxed);
                    self.slot(i, 0).store(DONE, Release);
                }
            }
        }
        let epoch = self.word(EPOCH_AT).load(Relaxed).wrapping_add(1);
        self.word(VERSION_AT).store(VERSION, Relaxed);
        self.word(EPOCH_AT).store(epoch, Relaxed);
        self.word(MAGIC_AT).store(MAGIC, Release);
        epoch
    }

    /// 停止服务：之后客体的新访问立即得到全 1。
    pub fn close(&self) {
        self.word(MAGIC_AT).store(0, Release);
    }

    /// 魔数仍是本宿主写下的：客体 nub 在每次启动时清掉它，所以它消失即客体重启了。
    fn served(&self) -> bool {
        self.word(MAGIC_AT).load(Acquire) == MAGIC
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
        println!("mailbox: {op} {offset:#05x} = {value:#010x}");
    }
}

/// 服务为何结束。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Ended {
    /// `stop`：魔数已撤下，在途请求已答完。
    Stopped,
    /// 客体重启（魔数被 nub 清掉）：设备的状态随之作废，BAR 所在 RAM 待新的心跳再确认。
    GuestRestarted,
}

/// 服务信箱页直到 `stop`（撤下魔数并把在途请求答完）或客体重启。
pub fn serve(page: Page, device: Device, stop: &AtomicBool) -> Ended {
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
        let mut drain_until: Option<Instant> = None;
        let ended = loop {
            let now = Instant::now();
            match drain_until {
                None if stop.load(Relaxed) => {
                    page.close();
                    drain_until = Some(now + DRAIN_FOR);
                }
                None if !page.served() => break Ended::GuestRestarted,
                Some(t) if now >= t => break Ended::Stopped,
                _ => {}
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
                        println!("mailbox: 未知操作 {op} @ {offset:#x}");
                        page.answer(i, u32::MAX);
                    }
                }
            }

            if any {
                last = now;
            } else {
                let idle = now - last;
                if idle < SPIN_FOR {
                    std::hint::spin_loop();
                } else if idle < YIELD_FOR {
                    thread::yield_now();
                } else {
                    timer.wait();
                }
            }
        };
        drop(resets);
        ended
    })
}

/// 高精度可等待定时器：空闲时每次等约 0.5 ms，比 Sleep(1) 的粒度细。
struct IdleTimer(Handle);

fn idle_timer() -> IdleTimer {
    // SAFETY: 普通 Win32 调用；失败时 wait 退化为 sleep。
    let h = unsafe {
        CreateWaitableTimerExW(std::ptr::null(), std::ptr::null(), CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)
    };
    IdleTimer(Handle(h))
}

impl IdleTimer {
    fn wait(&self) {
        if self.0.0.is_null() {
            thread::sleep(Duration::from_millis(1));
            return;
        }
        let due = -IDLE_WAIT_100NS;
        // SAFETY: 定时器句柄有效；相对时间，无完成例程。
        unsafe {
            SetWaitableTimer(self.0.0, &due, 0, None, std::ptr::null(), 0);
            WaitForSingleObject(self.0.0, INFINITE);
        }
    }
}
