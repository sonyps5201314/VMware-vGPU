//! VMware 控制台上的 Reims 显示器：guest/vmware-pci/ReimsSvgaScanout 的宿主一侧。
//!
//! WindowServer 加速呈现之后，帧只在宿主显存里，客体内存里没有。宿主逐帧用
//! rvg_graphics_device_read_display 把显示器所示读回，写进镜像区（OpenCore 的 UEFI/ReservedMemory
//! 预留的客体 RAM，MIRROR_PHYS 起 MIRROR_LENGTH 字节，两个缓冲轮替），再在信箱页 BLOCK_AT 起的块里
//! 发布；客体驱动把镜像区当一个 GMR，用 SVGA 的 BLIT_GMRFB_TO_SCREEN 把帧送上 VMware 的屏幕。
//!
//! 块（小端 u32，信箱页 0x800 起）：
//!   0  客体魔数 "RVSG"：客体驱动核实镜像区确为预留、GMR 已建好之后写，停下时清
//!   4  客体心跳：每 tick 加一
//!   8  客体已送完的帧号（它的栅栏过了）
//!   16 宿主帧号：帧和下面各字都写完后才加一；帧 g 在缓冲 g & 1
//!   20 宽，24 高，28 行跨度（字节）：缓冲 i 在镜像区 i * align(跨度 * 高, 4096) 处
//!   32 / 36 这一帧相对上一帧变了的行 [y0, y1)
//!
//! 宿主只在客体送完最新一帧后才写下一帧；等过 WAIT_GUEST 也只在客体至少送完上一帧时写（这时
//! 要写的缓冲不在它手里），客体见跳了帧就整屏送。客体的魔数或心跳不在（GUEST_GONE 内没跳）就
//! 一个字节都不写：镜像区只在客体驱动核实过它的这次启动里才确知是预留的。

use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::*};
use std::thread;
use std::time::{Duration, Instant};

use crate::mailbox::Page;
use crate::rvg::{self, Device};

/// guest/vmware-pci/Info.plist 的 ReimsSvgaMirror、ReimsSvgaMirrorLength：BAR 0 的页之下 126 MiB，
/// OpenCore 的预留从这里起到 BAR 2 之末。
pub const MIRROR_PHYS: u64 = 0x1_F800_0000;
pub const MIRROR_LENGTH: u64 = 0x07E0_0000;

const BLOCK_AT: usize = 0x800;
const GUEST_MAGIC: u32 = 0x4753_5652; // "RVSG"
const MAGIC_AT: usize = BLOCK_AT;
const BEAT_AT: usize = BLOCK_AT + 4;
const DONE_AT: usize = BLOCK_AT + 8;
const GEN_AT: usize = BLOCK_AT + 16;
const WIDTH_AT: usize = BLOCK_AT + 20;
const HEIGHT_AT: usize = BLOCK_AT + 24;
const STRIDE_AT: usize = BLOCK_AT + 28;
const TOP_AT: usize = BLOCK_AT + 32;
const BOTTOM_AT: usize = BLOCK_AT + 36;

/// 读回的节拍上限：60 Hz。
const FRAME_EVERY: Duration = Duration::from_micros(16_667);
/// 客体送完最新一帧之前等它的时长；之后它至少送完上一帧就写。
const WAIT_GUEST: Duration = Duration::from_millis(100);
/// 客体心跳停这么久即当客体驱动不在。
const GUEST_GONE: Duration = Duration::from_secs(1);
/// 客体不在时查它的间隔。
const ABSENT_POLL: Duration = Duration::from_millis(100);
/// 等客体送帧时查它的间隔。
const DONE_POLL: Duration = Duration::from_millis(1);
/// 统计行的间隔。
const TELL_EVERY: Duration = Duration::from_secs(10);

/// 镜像区在宿主视图里的起点。
#[derive(Clone, Copy)]
pub struct Mirror(*mut u8);
// SAFETY: 镜像区在进程结束前一直映射；只由镜像线程写。
unsafe impl Send for Mirror {}
unsafe impl Sync for Mirror {}

impl Mirror {
    /// # Safety
    /// `base` 起 MIRROR_LENGTH 字节在进程结束前一直映射、可读写。
    pub unsafe fn new(base: *mut u8) -> Self {
        Self(base)
    }
}

fn buffer_bytes(stride: usize, height: usize) -> usize {
    (stride * height).next_multiple_of(4096)
}

/// 帧 `frame` 与缓冲 `buf` 里一帧（同尺寸、行跨度 `stride`）不同的行 [y0, y1)；相同则 None。
fn changed_rows(frame: &[u8], buf: &[u8], stride: usize, height: usize) -> Option<(usize, usize)> {
    let row = |y: usize| (&frame[y * stride..(y + 1) * stride], &buf[y * stride..(y + 1) * stride]);
    let top = (0..height).find(|&y| {
        let (a, b) = row(y);
        a != b
    })?;
    let bottom = (top..height)
        .rev()
        .find(|&y| {
            let (a, b) = row(y);
            a != b
        })
        .map_or(top + 1, |y| y + 1);
    Some((top, bottom))
}

struct Stats {
    reads: u64,
    read_time: Duration,
    published: u64,
    rows: u64,
    since: Instant,
}

/// 设备活着时把显示器逐帧送进镜像区，直到 `stop`。
pub fn mirror(page: Page, mirror: Mirror, device: Device, stop: &AtomicBool) {
    let word = |at| -> &AtomicU32 { page.word(at) };
    let mut frame: Vec<u8> = Vec::new();
    let mut generation = word(GEN_AT).load(Relaxed);
    let mut last_beat = word(BEAT_AT).load(Relaxed);
    // 心跳上次跳的时刻：宿主起来时客体的心跳是旧是新不知道，见它跳了才算在。
    let mut beat_at: Option<Instant> = None;
    let mut present = false;
    let mut published_at = Instant::now();
    // 当前尺寸 (宽, 高)，各缓冲是否已有本进程按当前尺寸写的帧，上次发布的变动行。
    let mut size = (0usize, 0usize);
    let mut written = [false; 2];
    let mut last_dirty = (0usize, 0usize);
    let mut failed = false;
    let mut stats = Stats { reads: 0, read_time: Duration::ZERO, published: 0, rows: 0, since: Instant::now() };
    while !stop.load(Relaxed) {
        let started = Instant::now();
        let beat = word(BEAT_AT).load(Acquire);
        if beat != last_beat {
            last_beat = beat;
            beat_at = Some(started);
        }
        let alive = word(MAGIC_AT).load(Acquire) == GUEST_MAGIC
            && beat_at.is_some_and(|t| started.duration_since(t) < GUEST_GONE);
        if !alive {
            if present {
                println!("SVGA：客体驱动不在了，停止往镜像区写");
                present = false;
            }
            thread::sleep(ABSENT_POLL);
            continue;
        }
        let fresh = !present;
        if fresh {
            println!("SVGA：客体驱动在（帧号 {generation}，已送完 {}）：开始往镜像区写", word(DONE_AT).load(Relaxed));
            present = true;
            written = [false; 2];
        }
        let done = word(DONE_AT).load(Acquire);
        if !fresh && done != generation {
            let waited = started.duration_since(published_at) >= WAIT_GUEST;
            if !waited || done.wrapping_add(1) != generation {
                thread::sleep(DONE_POLL);
                continue;
            }
        }

        let (mut w, mut h) = (0u32, 0u32);
        let read_started = Instant::now();
        // SAFETY: 设备在本线程结束前不释放；frame 可写 len 字节。
        let mut status = unsafe {
            rvg::rvg_graphics_device_read_display(device.0, frame.as_mut_ptr(), frame.len(), &mut w, &mut h)
        };
        let need = w as usize * h as usize * 4;
        if status == rvg::RVG_ERR_INVALID_ARGUMENT && need > frame.len() {
            frame.resize(need, 0);
            // SAFETY: 同上。
            status = unsafe {
                rvg::rvg_graphics_device_read_display(device.0, frame.as_mut_ptr(), frame.len(), &mut w, &mut h)
            };
        }
        stats.reads += 1;
        stats.read_time += read_started.elapsed();
        if status != rvg::RVG_OK {
            if !failed {
                println!("SVGA：读回显示器失败：{}", rvg::status_message(status));
                failed = true;
            }
            pace(started);
            continue;
        }
        failed = false;
        let (width, height) = (w as usize, h as usize);
        let stride = width * 4;
        let bytes = buffer_bytes(stride, height);
        if width == 0 || height == 0 || 2 * bytes as u64 > MIRROR_LENGTH {
            if size != (width, height) {
                println!("SVGA：{width}x{height} 的帧放不进 {MIRROR_LENGTH:#x} 字节的镜像区的两个缓冲");
                size = (width, height);
            }
            pace(started);
            continue;
        }
        if size != (width, height) {
            println!("SVGA：显示器 {width}x{height}");
            size = (width, height);
            written = [false; 2];
        }
        let frame = &frame[..stride * height];
        let latest = (generation & 1) as usize;
        let target = latest ^ 1;
        // SAFETY: 两个缓冲都在镜像区内（上面查过）；客体只读不写。
        let buf = |i: usize| unsafe { std::slice::from_raw_parts_mut(mirror.0.add(i * bytes), stride * height) };
        let dirty = if written[latest] {
            match changed_rows(frame, buf(latest), stride, height) {
                Some(d) => d,
                None => {
                    pace(started);
                    continue;
                }
            }
        } else {
            (0, height)
        };
        // 目标缓冲里是上上帧：与本帧不同的行只在上次与这次的变动行里。
        let copy = if written[target] { (dirty.0.min(last_dirty.0), dirty.1.max(last_dirty.1)) } else { (0, height) };
        let dst = buf(target);
        dst[copy.0 * stride..copy.1 * stride].copy_from_slice(&frame[copy.0 * stride..copy.1 * stride]);
        written[target] = true;
        last_dirty = dirty;
        let blit = if fresh { (0, height) } else { dirty };
        word(WIDTH_AT).store(w, Relaxed);
        word(HEIGHT_AT).store(h, Relaxed);
        word(STRIDE_AT).store(stride as u32, Relaxed);
        word(TOP_AT).store(blit.0 as u32, Relaxed);
        word(BOTTOM_AT).store(blit.1 as u32, Relaxed);
        generation = generation.wrapping_add(1);
        // 帧号的 Release 让客体先看见缓冲与各字。
        word(GEN_AT).store(generation, Release);
        published_at = Instant::now();
        stats.published += 1;
        stats.rows += (blit.1 - blit.0) as u64;
        if stats.since.elapsed() >= TELL_EVERY {
            println!(
                "SVGA：{:.0} s 内读回 {} 次（平均 {:.2} ms），发布 {} 帧（平均 {} 行）",
                stats.since.elapsed().as_secs_f64(),
                stats.reads,
                stats.read_time.as_secs_f64() * 1000.0 / stats.reads.max(1) as f64,
                stats.published,
                stats.rows / stats.published.max(1),
            );
            stats = Stats { reads: 0, read_time: Duration::ZERO, published: 0, rows: 0, since: Instant::now() };
        }
        pace(started);
    }
}

/// 睡到本轮起点之后一个 FRAME_EVERY。
fn pace(started: Instant) {
    if let Some(left) = FRAME_EVERY.checked_sub(started.elapsed()) {
        thread::sleep(left);
    }
}
