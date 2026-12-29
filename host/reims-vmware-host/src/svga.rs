//! VMware 控制台上的 Reims 显示器：guest/vmware-pci/ReimsSvgaScanout 的宿主一侧。
//!
//! WindowServer 加速呈现之后，帧只在宿主显存里，客体内存里没有。宿主逐帧用
//! rvg_graphics_device_display_frame_at 取显示器所示：库在 GPU 上画好、拷进它自己的（宿主带缓存的）内存，
//! 宿主原地读，不经 CPU 拷贝；画面自上一帧没变时库什么也不做、只答没有新帧。宿主把它写进镜像区
//! （OpenCore 的 UEFI/ReservedMemory 预留的客体 RAM，MIRROR_PHYS 起 MIRROR_LENGTH 字节，两个缓冲轮替），
//! 再在信箱页 BLOCK_AT 起的块里发布；客体驱动把镜像区当一个 GMR，用 SVGA 的 BLIT_GMRFB_TO_SCREEN 把帧
//! 送上 VMware 的屏幕。宿主手里留着最新一帧（Held），直到下一帧到来或镜像线程结束才交还，设备释放之前。
//!
//! 读回只画扫描输出或呈现的表面，不含硬件光标（库的窗口另画它）。光标经库的 cursor_* 回调到这里：
//! 图像写进镜像区末尾 CURSOR_AREA 里的两个槽之一（图像 n 在槽 n & 1，预乘 alpha 的 BGRA），位置与
//! 显隐写进块里；客体驱动以 SVGA 的 DEFINE_ALPHA_CURSOR 与 CURSOR4 寄存器交给 VMware。
//!
//! 块（小端 u32，信箱页 0x800 起）：
//!   0  客体魔数 "RVSG"：客体驱动核实镜像区确为预留、GMR 已建好之后写，每 tick 重写，停下时清
//!   4  客体心跳：每 tick 加一
//!   8  客体已送完的帧号（它的栅栏过了）
//!   16 宿主帧号：帧和下面各字都写完后才加一；帧 g 在缓冲 g & 1
//!   20 宽，24 高，28 行跨度（字节）：缓冲 i 在镜像区 i * align(跨度 * 高, 4096) 处。宽高是显示器的，
//!      或比它多一列 / 一行、补齐到 VMware 控制台视图的（padded）
//!   32 / 36 这一帧相对上一帧变了的行 [y0, y1)
//!   40 光标图像号：图像与下面四个字写完后才加一
//!   44 宽，48 高，52 / 56 热点
//!   60 光标位置号：下面三个字写完后才加一
//!   64 / 68 热点所在的显示器像素，72 是否显示
//!
//! 宿主只在客体送完最新一帧后才写下一帧；等过 WAIT_GUEST 也只在客体至少送完上一帧时写（这时
//! 要写的缓冲不在它手里），客体见跳了帧就整屏送。客体的魔数或心跳不在（GUEST_GONE 内没跳）就
//! 一个字节都不写：镜像区只在客体驱动核实过它的这次启动里才确知是预留的。显示器上出现非黑的
//! 画面之前也一帧不发（Frames::lit），开机时 VMware 窗口留在固件的帧缓冲上，显示启动进度。

use std::ffi::c_void;
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::*};
use std::thread::{self, Thread};
use std::time::{Duration, Instant};

use crate::mailbox::Page;
use crate::rvg::{self, Device};
use crate::say;

/// guest/vmware-pci/Info.plist 的 ReimsSvgaMirror、ReimsSvgaMirrorLength：BAR 0 的页之下 126 MiB，
/// OpenCore 的预留从这里起到 BAR 2 之末。
pub const MIRROR_PHYS: u64 = 0x1_F800_0000;
pub const MIRROR_LENGTH: u64 = 0x07E0_0000;
/// 镜像区末尾的光标槽，两个，各 CURSOR_SLOT 字节；帧的两个缓冲在它之前。
const CURSOR_SLOT: usize = 64 * 1024;
const CURSOR_AREA: usize = 2 * CURSOR_SLOT;
const FRAMES_LENGTH: u64 = MIRROR_LENGTH - CURSOR_AREA as u64;
/// svga_reg.h 的 SVGA_MAX_CURSOR_CMD_BYTES、SVGA_MAX_CURSOR_CMD_DIMENSION：DEFINE_ALPHA_CURSOR 的
/// 上限。更大的图像逐次缩一半。
const CURSOR_MAX_BYTES: usize = 40 * 1024;
const CURSOR_MAX_SIDE: usize = 1024;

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
const CURSOR_IMAGE_AT: usize = BLOCK_AT + 40;
const CURSOR_WIDTH_AT: usize = BLOCK_AT + 44;
const CURSOR_HEIGHT_AT: usize = BLOCK_AT + 48;
const CURSOR_HOT_X_AT: usize = BLOCK_AT + 52;
const CURSOR_HOT_Y_AT: usize = BLOCK_AT + 56;
const CURSOR_MOVE_AT: usize = BLOCK_AT + 60;
const CURSOR_X_AT: usize = BLOCK_AT + 64;
const CURSOR_Y_AT: usize = BLOCK_AT + 68;
const CURSOR_SHOWN_AT: usize = BLOCK_AT + 72;

/// 两次取到新帧之间至少隔这么久（约 80 Hz 封顶）。客体按自己的节拍（60 Hz）呈现，宿主若也按固定
/// 60 Hz 去取，两边相位漂移，常有两次呈现落进宿主的同一个间隔、前一帧被盖掉：客体画 60 帧时窗口里只有
/// 52–56 帧（evidence/2026-12-23/display-rate）。所以隔够之后每 POLL_EVERY 问一次库，呈现一到即取：
/// 画面没变时库只比几个计数、不动 GPU。下限防的是显示器显示客体扫描输出（首次呈现之前，每次都算
/// 新帧）时把读回跑满 GPU。
///
/// 这里的 park_timeout 都要本进程 1 ms 的计时器分辨率（独立进程：main.rs 的 timeBeginPeriod，
/// throttle.rs 解了忽略它的节流；进程内：vmx 自己设的）：按缺省的 15.6 ms 滴答走时，每次等待都多等
/// 一个滴答，整屏动画在 VMware 窗口里只有约 30 帧/秒。
///
/// 12 ms 是 60 Hz 时的值；显示器的刷新率更高时按比例缩短（[`frame_gap`]）。
const FRAME_GAP_AT_60: Duration = Duration::from_millis(12);

/// 显示器现在的刷新率下，两次取到新帧之间至少隔多久：周期的 72%。
fn frame_gap() -> Duration {
    FRAME_GAP_AT_60 * 60 / crate::console::refresh_hz()
}
/// 隔够 frame_gap 后问库有没有新帧的间隔。
const POLL_EVERY: Duration = Duration::from_millis(1);
/// 这么久没有新帧就改按 IDLE_POLL 问，免得每毫秒醒一次（静止的桌面也每秒约两帧：菜单栏的钟等，
/// 阈值长了就几乎一直在每毫秒问）；新帧一到即回到 POLL_EVERY。30 帧/秒的内容仍在快问里。
const IDLE_AFTER: Duration = Duration::from_millis(100);
const IDLE_POLL: Duration = Duration::from_micros(16_667);
/// 客体送完最新一帧之前等它的时长；之后它至少送完上一帧就写。
const WAIT_GUEST: Duration = Duration::from_millis(100);
/// 客体心跳停这么久即当客体驱动不在。
const GUEST_GONE: Duration = Duration::from_secs(1);
/// 客体不在时查它的间隔。
const ABSENT_POLL: Duration = Duration::from_millis(100);
/// 等客体送帧时查它的间隔。
const DONE_POLL: Duration = Duration::from_millis(1);
/// 显示器还全黑时读回的间隔（见 Frames::lit）。
const UNLIT_EVERY: Duration = Duration::from_millis(100);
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

    /// # Safety
    /// `[at, at + len)` 在镜像区内，且此刻没有别的引用。
    #[allow(clippy::mut_from_ref)]
    unsafe fn bytes(&self, at: usize, len: usize) -> &mut [u8] {
        unsafe { std::slice::from_raw_parts_mut(self.0.add(at), len) }
    }
}

/// 光标：库的回调只记在这里并叫醒镜像线程（回调在库的显示线程上，可能晚于设备释放，不能碰设备）；
/// 镜像线程在客体驱动在时把它写进镜像区与块。
struct Cursor {
    /// 预乘 alpha 的 BGRA（小端 u32 即 0xAARRGGBB）。
    image: Vec<u32>,
    width: u32,
    height: u32,
    hot: (u32, u32),
    shown: bool,
    image_changed: bool,
    moved: bool,
}

static CURSOR: Mutex<Cursor> = Mutex::new(Cursor {
    image: Vec::new(),
    width: 0,
    height: 0,
    hot: (0, 0),
    shown: false,
    image_changed: false,
    moved: false,
});
/// 正在跑的镜像线程，光标一变就叫醒它。
static WAKE: Mutex<Option<Thread>> = Mutex::new(None);

fn wake() {
    if let Some(t) = WAKE.lock().unwrap().as_ref() {
        t.unpark();
    }
}

/// 把直通 alpha 的 RGBA 转成预乘的 BGRA。
fn premultiplied(rgba: &[u8]) -> Vec<u32> {
    (rgba.as_chunks::<4>().0.iter())
        .map(|p| {
            let a = p[3] as u32;
            let m = |c: u8| (c as u32 * a + 127) / 255;
            m(p[2]) | (m(p[1]) << 8) | (m(p[0]) << 16) | (a << 24)
        })
        .collect()
}

/// 宽高各缩一半（2x2 取平均，预乘值可直接平均）。
fn halved(image: &[u32], width: usize, height: usize) -> (Vec<u32>, usize, usize) {
    let (w, h) = (width.div_ceil(2), height.div_ceil(2));
    let mut out = Vec::with_capacity(w * h);
    for y in 0..h {
        for x in 0..w {
            let mut sum = [0u32; 4];
            let mut n = 0;
            for (sx, sy) in [(2 * x, 2 * y), (2 * x + 1, 2 * y), (2 * x, 2 * y + 1), (2 * x + 1, 2 * y + 1)] {
                if sx < width && sy < height {
                    let p = image[sy * width + sx];
                    for (i, s) in sum.iter_mut().enumerate() {
                        *s += (p >> (8 * i)) & 0xff;
                    }
                    n += 1;
                }
            }
            out.push(sum.iter().enumerate().fold(0, |v, (i, s)| v | ((s / n) << (8 * i))));
        }
    }
    (out, w, h)
}

/// RvgGraphicsCallbacks 的 cursor_glyph。设备只有显示器 0，VMware 窗口也只显示它。
pub unsafe extern "C" fn cursor_glyph(_: *mut c_void, display: u32, glyph: *const rvg::CursorGlyph) {
    if display != 0 {
        return;
    }
    // SAFETY: 库给的图像在回调期间有效。
    let Some(g) = (unsafe { glyph.as_ref() }) else { return };
    let (mut w, mut h) = (g.width as usize, g.height as usize);
    if g.rgba.is_null() || w == 0 || h == 0 || g.rgba_length < w * h * 4 {
        return;
    }
    // SAFETY: 同上，rgba 至少 rgba_length 字节。
    let mut image = premultiplied(unsafe { std::slice::from_raw_parts(g.rgba, w * h * 4) });
    let (mut hx, mut hy) = (g.hot_spot.x as u32, g.hot_spot.y as u32);
    while w * h * 4 > CURSOR_MAX_BYTES || w > CURSOR_MAX_SIDE || h > CURSOR_MAX_SIDE {
        (image, w, h) = halved(&image, w, h);
        (hx, hy) = (hx / 2, hy / 2);
    }
    let mut c = CURSOR.lock().unwrap();
    c.image = image;
    c.width = w as u32;
    c.height = h as u32;
    c.hot = (hx.min(w as u32 - 1), hy.min(h as u32 - 1));
    c.image_changed = true;
    drop(c);
    wake();
}

/// RvgGraphicsCallbacks 的 cursor_show。
pub unsafe extern "C" fn cursor_show(_: *mut c_void, display: u32, show: u8) {
    if display != 0 {
        return;
    }
    let mut c = CURSOR.lock().unwrap();
    c.shown = show != 0;
    c.moved = true;
    drop(c);
    wake();
}

/// RvgGraphicsCallbacks 的 cursor_move：位置由镜像线程向设备要。
pub unsafe extern "C" fn cursor_move(_: *mut c_void, display: u32) {
    if display != 0 {
        return;
    }
    CURSOR.lock().unwrap().moved = true;
    wake();
}

fn buffer_bytes(stride: usize, height: usize) -> usize {
    (stride * height).next_multiple_of(4096)
}

/// 发布的帧的尺寸：显示器的 `frame` 宽高中比请求的模式（console::asked，VMware 控制台视图的大小）
/// 正好少一个像素的那边补一个。库在独显上把宽高取到偶数，视图是奇数时少的就是这一个；客体按发布的
/// 尺寸定义 SVGA 屏幕，VMware 屏幕就和视图一样大，不在两边留黑。补的那列 / 那行重复最后一列 / 一行。
/// 差得更多（统一内存设备上宽取 16 的倍数、或视图超出 console 的上下限）时不补，照旧居中。
fn padded((width, height): (usize, usize), asked: Option<(u32, u32)>) -> (usize, usize) {
    let Some((aw, ah)) = asked else { return (width, height) };
    let side = |have: usize, want: u32| if want as usize == have + 1 { have + 1 } else { have };
    (side(width, aw), side(height, ah))
}

/// 帧 `frame`（行跨度 `frame_stride`）的前 `height` 行与缓冲 `buf`（行跨度 `stride`，每行开头
/// `frame_stride` 字节是帧的那一行）里一帧不同的行 [y0, y1)；相同则 None。
fn changed_rows(frame: &[u8], frame_stride: usize, buf: &[u8], stride: usize, height: usize) -> Option<(usize, usize)> {
    let differs = |y: usize| frame[y * frame_stride..(y + 1) * frame_stride] != buf[y * stride..y * stride + frame_stride];
    let top = (0..height).find(|&y| differs(y))?;
    let bottom = (top..height).rev().find(|&y| differs(y)).map_or(top + 1, |y| y + 1);
    Some((top, bottom))
}

/// 把帧 `frame`（`width` x `height`）的 [rows.0, rows.1) 行（发布的尺寸里的行号）写进缓冲 `buf`
/// （每行 `stride` 字节、`out_width` 像素）：超出帧的那一行取帧的最后一行，超出帧的那一列取该行最后一个像素。
fn write_rows(frame: &[u8], (width, height): (usize, usize), buf: &mut [u8], stride: usize, out_width: usize, rows: (usize, usize)) {
    let frame_stride = width * 4;
    for y in rows.0..rows.1 {
        let src = &frame[y.min(height - 1) * frame_stride..][..frame_stride];
        let row = &mut buf[y * stride..][..out_width * 4];
        row[..frame_stride].copy_from_slice(src);
        for extra in row[frame_stride..].as_chunks_mut::<4>().0 {
            extra.copy_from_slice(&src[frame_stride - 4..]);
        }
    }
}

struct Stats {
    /// 取到新帧的次数与所用时间（库在 GPU 上画、拷，并等它画完）。
    reads: u64,
    read_time: Duration,
    /// 显示器仍是手里那一帧的次数：库没动 GPU。
    unchanged: u64,
    published: u64,
    rows: u64,
    /// 发布的帧比较变动行、写进客体缓冲所用的 CPU 时间。
    write_time: Duration,
    cursor_images: u64,
    cursor_moves: u64,
    /// 发布后多久见到客体送完（DONE），见到时量；含宿主自己隔 frame_gap 的那段。
    done_seen: u64,
    done_time: Duration,
    done_max: Duration,
    /// 宿主到点要取帧、客体还没送完时等它的小睡：次数与实际睡的时长（也看出本进程的计时器精度）。
    naps: u64,
    nap_time: Duration,
    since: Instant,
}

impl Stats {
    fn new() -> Self {
        Self {
            reads: 0,
            read_time: Duration::ZERO,
            unchanged: 0,
            published: 0,
            rows: 0,
            write_time: Duration::ZERO,
            cursor_images: 0,
            cursor_moves: 0,
            done_seen: 0,
            done_time: Duration::ZERO,
            done_max: Duration::ZERO,
            naps: 0,
            nap_time: Duration::ZERO,
            since: Instant::now(),
        }
    }
}

/// 库给的一帧：BGRA，`height` 行、每行 `width * 4` 字节，交还（Drop）之前库不再写它。
struct Held {
    frame: *mut rvg::DisplayFrame,
    pixels: *const u8,
    width: u32,
    height: u32,
}

impl Held {
    fn pixels(&self) -> &[u8] {
        // SAFETY: 库给的帧在交还之前一直映射、不变，正好这么多字节。
        unsafe { std::slice::from_raw_parts(self.pixels, self.width as usize * self.height as usize * 4) }
    }
}

impl Drop for Held {
    fn drop(&mut self) {
        // SAFETY: 帧来自 rvg_graphics_device_display_frame_at、只交还这一次；镜像线程在设备释放与
        // rvg_quiesce_for_exit 之前结束，帧随它交还。
        unsafe { rvg::rvg_display_frame_release(self.frame) };
    }
}

/// 帧的发布状态。
struct Frames {
    generation: u32,
    published_at: Instant,
    /// 已量过客体送完这一代的时刻（Stats::done_*）。
    done_noted: bool,
    /// 当前尺寸 (宽, 高)。
    size: (usize, usize),
    /// 发布的尺寸（padded：补齐到控制台视图）。
    out: (usize, usize),
    /// 各缓冲是否已有本进程按当前尺寸写的帧。
    written: [bool; 2],
    /// 上次发布的变动行。
    last_dirty: (usize, usize),
    /// 下一帧整屏发布（客体驱动刚出现）。
    whole: bool,
    failed: bool,
    /// 显示器上出现过非黑的画面。此前一帧也不发：客体驱动在宿主的第一帧到来时才把 SVGA 从固件的
    /// 帧缓冲切到镜像，而开机时 WindowServer 起来之前 Reims 显示器全黑，内核的启动进度（苹果标志与
    /// 进度条，或 -v 的文字）画在固件的帧缓冲上，早切了 VMware 窗口就一直黑到登录。
    lit: bool,
    /// 手里那一帧的编号（库给的，从 1 起；0 是还没有），下次取帧时交给库比较。
    count: u64,
    held: Option<Held>,
}

/// 设备活着时把显示器逐帧、光标随变送进镜像区，直到 `stop`。
pub fn mirror(page: Page, mirror: Mirror, device: Device, stop: &AtomicBool) {
    *WAKE.lock().unwrap() = Some(thread::current());
    let word = |at| -> &AtomicU32 { page.word(at) };
    let mut frames = Frames {
        generation: word(GEN_AT).load(Relaxed),
        published_at: Instant::now(),
        done_noted: true,
        size: (0, 0),
        out: (0, 0),
        written: [false; 2],
        last_dirty: (0, 0),
        whole: true,
        failed: false,
        lit: false,
        count: 0,
        held: None,
    };
    let mut cursor_image = word(CURSOR_IMAGE_AT).load(Relaxed);
    let mut cursor_move = word(CURSOR_MOVE_AT).load(Relaxed);
    let mut last_beat = word(BEAT_AT).load(Relaxed);
    // 心跳上次跳的时刻：宿主起来时客体的心跳是旧是新不知道，见它跳了才算在。
    let mut beat_at: Option<Instant> = None;
    let mut present = false;
    // 下次最早何时问库，与上次取到新帧的时刻（见 frame_gap）。
    let mut next_read = Instant::now();
    let mut last_new = Instant::now();
    let mut stats = Stats::new();
    while !stop.load(Relaxed) {
        let now = Instant::now();
        let beat = word(BEAT_AT).load(Acquire);
        if beat != last_beat {
            last_beat = beat;
            beat_at = Some(now);
        }
        let alive = word(MAGIC_AT).load(Acquire) == GUEST_MAGIC
            && beat_at.is_some_and(|t| now.duration_since(t) < GUEST_GONE);
        if !alive {
            if present {
                say!("SVGA：客体驱动不在了，停止往镜像区写");
                present = false;
            }
            thread::park_timeout(ABSENT_POLL);
            continue;
        }
        if !present {
            say!(
                "SVGA：客体驱动在（帧号 {}，已送完 {}）：开始往镜像区写",
                frames.generation,
                word(DONE_AT).load(Relaxed)
            );
            present = true;
            frames.written = [false; 2];
            frames.whole = true;
            let mut c = CURSOR.lock().unwrap();
            c.image_changed |= !c.image.is_empty();
            c.moved = true;
        }

        // 光标先于帧：它不等读回。
        push_cursor(page, mirror, device, &mut cursor_image, &mut cursor_move, &mut stats);

        if now < next_read {
            thread::park_timeout(next_read - now);
            continue;
        }
        let done = word(DONE_AT).load(Acquire);
        if done == frames.generation && !frames.done_noted {
            frames.done_noted = true;
            let lag = now.duration_since(frames.published_at);
            stats.done_seen += 1;
            stats.done_time += lag;
            stats.done_max = stats.done_max.max(lag);
        }
        if !frames.whole && done != frames.generation {
            let waited = now.duration_since(frames.published_at) >= WAIT_GUEST;
            if !waited || done.wrapping_add(1) != frames.generation {
                let nap = Instant::now();
                thread::park_timeout(DONE_POLL);
                stats.naps += 1;
                stats.nap_time += nap.elapsed();
                continue;
            }
        }
        let fresh = publish_frame(page, mirror, device, &mut frames, &mut stats);
        next_read = if !frames.lit {
            now + UNLIT_EVERY
        } else if fresh {
            last_new = now;
            now + frame_gap()
        } else if now.duration_since(last_new) >= IDLE_AFTER {
            Instant::now() + IDLE_POLL
        } else {
            Instant::now() + POLL_EVERY
        };

        if stats.since.elapsed() >= TELL_EVERY && (stats.published > 0 || stats.cursor_moves > 0) {
            say!(
                "SVGA：{:.0} s 内取到新帧 {} 次（平均 {:.2} ms）、画面未变 {} 次，发布 {} 帧（平均 {} 行，比较与写入平均 {:.2} ms），客体送完平均 {:.1} ms（最长 {:.1}），等客体小睡 {} 次（平均 {:.2} ms），光标图像 {} 次、位置 {} 次",
                stats.since.elapsed().as_secs_f64(),
                stats.reads,
                stats.read_time.as_secs_f64() * 1000.0 / stats.reads.max(1) as f64,
                stats.unchanged,
                stats.published,
                stats.rows / stats.published.max(1),
                stats.write_time.as_secs_f64() * 1000.0 / stats.published.max(1) as f64,
                stats.done_time.as_secs_f64() * 1000.0 / stats.done_seen.max(1) as f64,
                stats.done_max.as_secs_f64() * 1000.0,
                stats.naps,
                stats.nap_time.as_secs_f64() * 1000.0 / stats.naps.max(1) as f64,
                stats.cursor_images,
                stats.cursor_moves,
            );
            stats = Stats::new();
        }
    }
    *WAKE.lock().unwrap() = None;
}

/// 取显示器的新一帧（画面没变就没有，整屏发布时用手里那一帧）；与客体手里最新一帧不同就写进另一个
/// 缓冲并发布。返回库是否给了新帧（用了 GPU）。
fn publish_frame(page: Page, mirror: Mirror, device: Device, f: &mut Frames, stats: &mut Stats) -> bool {
    let word = |at| -> &AtomicU32 { page.word(at) };
    let mut count = f.count;
    let mut frame = std::ptr::null_mut();
    let mut pixels = std::ptr::null_mut();
    let (mut w, mut h) = (0u32, 0u32);
    let read_started = Instant::now();
    // SAFETY: 设备在镜像线程结束前不释放；各出参可写，count 可读。
    let status = unsafe {
        rvg::rvg_graphics_device_display_frame_at(device.0, 0, &mut count, &mut frame, &mut pixels, &mut w, &mut h)
    };
    if status != rvg::RVG_OK {
        if !f.failed {
            say!("SVGA：取显示器的帧失败：{}", rvg::status_message(status));
            f.failed = true;
        }
        return false;
    }
    f.failed = false;
    let fresh = !frame.is_null();
    if !fresh {
        // 显示器仍是手里这一帧，库没动 GPU；只有整屏发布要再送它一次（还没出画面时它查过是黑的）。
        stats.unchanged += 1;
        if !f.whole || !f.lit {
            return fresh;
        }
    } else {
        stats.reads += 1;
        stats.read_time += read_started.elapsed();
        f.count = count;
        // 换下的上一帧交还给库，作它画下一帧的缓冲。
        f.held = Some(Held { frame, pixels, width: w, height: h });
    }
    let Some(held) = &f.held else { return fresh };
    let (width, height) = (held.width as usize, held.height as usize);
    let (out_width, out_height) = padded((width, height), crate::console::asked());
    let stride = out_width * 4;
    let bytes = buffer_bytes(stride, out_height);
    if width == 0 || height == 0 || 2 * bytes as u64 > FRAMES_LENGTH {
        if f.size != (width, height) {
            say!("SVGA：{width}x{height} 的帧放不进镜像区的两个缓冲（{FRAMES_LENGTH:#x} 字节）");
            f.size = (width, height);
        }
        return fresh;
    }
    if f.size != (width, height) || f.out != (out_width, out_height) {
        if (out_width, out_height) == (width, height) {
            say!("SVGA：显示器 {width}x{height}");
        } else {
            say!("SVGA：显示器 {width}x{height}，补齐到 VMware 控制台的 {out_width}x{out_height}");
        }
        f.size = (width, height);
        f.out = (out_width, out_height);
        f.written = [false; 2];
    }
    let frame = held.pixels();
    if !f.lit {
        // BGRA：蓝绿红全 0 即黑，alpha 不论。
        if frame.as_chunks::<4>().0.iter().all(|p| p[..3] == [0, 0, 0]) {
            return fresh;
        }
        say!("SVGA：显示器上有了画面：开始发布（此前客体的 VMware 窗口显示固件的帧缓冲）");
        f.lit = true;
    }
    let latest = (f.generation & 1) as usize;
    let target = latest ^ 1;
    // SAFETY: 两个缓冲都在镜像区的帧部分内（上面查过），彼此不重叠；客体只读不写。
    let buf = |i: usize| unsafe { mirror.bytes(i * bytes, stride * out_height) };
    let write_started = Instant::now();
    let dirty = if f.written[latest] {
        match changed_rows(frame, width * 4, buf(latest), stride, height) {
            // 补的那一行跟着帧的最后一行变。
            Some((top, bottom)) => (top, if bottom == height { out_height } else { bottom }),
            None if f.whole => (0, out_height),
            None => return fresh,
        }
    } else {
        (0, out_height)
    };
    // 目标缓冲里是上上帧：与本帧不同的行只在上次与这次的变动行里。
    let copy = if f.written[target] { (dirty.0.min(f.last_dirty.0), dirty.1.max(f.last_dirty.1)) } else { (0, out_height) };
    write_rows(frame, (width, height), buf(target), stride, out_width, copy);
    stats.write_time += write_started.elapsed();
    f.written[target] = true;
    f.last_dirty = dirty;
    let blit = if f.whole { (0, out_height) } else { dirty };
    word(WIDTH_AT).store(out_width as u32, Relaxed);
    word(HEIGHT_AT).store(out_height as u32, Relaxed);
    word(STRIDE_AT).store(stride as u32, Relaxed);
    word(TOP_AT).store(blit.0 as u32, Relaxed);
    word(BOTTOM_AT).store(blit.1 as u32, Relaxed);
    f.generation = f.generation.wrapping_add(1);
    // 帧号的 Release 让客体先看见缓冲与各字。
    word(GEN_AT).store(f.generation, Release);
    // 进程内：借 SVGA 的 MSI 叫醒客体，ReimsSvgaScanout 见有未送的帧就当即 blit，不等它的 tick
    // （独立进程与客体没登记 MSI 时 pulse 什么都不做，客体照旧按 tick 取）。
    crate::vmx::pulse();
    f.published_at = Instant::now();
    f.done_noted = false;
    f.whole = false;
    stats.published += 1;
    stats.rows += (blit.1 - blit.0) as u64;
    fresh
}

/// 光标的图像或位置变了就写进镜像区与块。
fn push_cursor(page: Page, mirror: Mirror, device: Device, image_no: &mut u32, move_no: &mut u32, stats: &mut Stats) {
    let word = |at| -> &AtomicU32 { page.word(at) };
    let mut c = CURSOR.lock().unwrap();
    if c.image_changed {
        c.image_changed = false;
        let next = image_no.wrapping_add(1);
        let slot = FRAMES_LENGTH as usize + (next & 1) as usize * CURSOR_SLOT;
        // SAFETY: 槽在镜像区末尾的光标部分内；图像不超过 CURSOR_MAX_BYTES < CURSOR_SLOT。
        let dst = unsafe { mirror.bytes(slot, c.image.len() * 4) };
        for (d, p) in dst.as_chunks_mut::<4>().0.iter_mut().zip(&c.image) {
            *d = p.to_le_bytes();
        }
        word(CURSOR_WIDTH_AT).store(c.width, Relaxed);
        word(CURSOR_HEIGHT_AT).store(c.height, Relaxed);
        word(CURSOR_HOT_X_AT).store(c.hot.0, Relaxed);
        word(CURSOR_HOT_Y_AT).store(c.hot.1, Relaxed);
        word(CURSOR_IMAGE_AT).store(next, Release);
        *image_no = next;
        stats.cursor_images += 1;
    }
    if c.moved {
        c.moved = false;
        let shown = c.shown;
        drop(c);
        // SAFETY: 设备在镜像线程结束前不释放。
        let at = unsafe { rvg::rvg_graphics_device_cursor_position(device.0, 0) };
        word(CURSOR_X_AT).store(at.x.into(), Relaxed);
        word(CURSOR_Y_AT).store(at.y.into(), Relaxed);
        word(CURSOR_SHOWN_AT).store(shown.into(), Relaxed);
        *move_no = move_no.wrapping_add(1);
        word(CURSOR_MOVE_AT).store(*move_no, Release);
        stats.cursor_moves += 1;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pads_only_the_one_pixel_an_odd_view_lacks() {
        assert_eq!(padded((2058, 1372), Some((2059, 1373))), (2059, 1373));
        assert_eq!(padded((2058, 1372), Some((2058, 1373))), (2058, 1373));
        assert_eq!(padded((2058, 1372), Some((2058, 1372))), (2058, 1372));
        // 统一内存设备上宽取 16 的倍数：差得多时不补。
        assert_eq!(padded((2048, 1372), Some((2059, 1372))), (2048, 1372));
        assert_eq!(padded((2058, 1372), None), (2058, 1372));
    }

    #[test]
    fn writes_the_last_column_and_row_again_into_the_padding() {
        // 2 x 2 的帧补成 3 x 3：每个像素的四个字节都是它的编号。
        let px = |n: u8| [n; 4];
        let frame: Vec<u8> = [1, 2, 3, 4].into_iter().flat_map(px).collect();
        let stride = 3 * 4;
        let mut buf = vec![0u8; stride * 3];
        write_rows(&frame, (2, 2), &mut buf, stride, 3, (0, 3));
        let want: Vec<u8> = [1, 2, 2, 3, 4, 4, 3, 4, 4].into_iter().flat_map(px).collect();
        assert_eq!(buf, want);
        assert_eq!(changed_rows(&frame, 8, &buf, stride, 2), None);
        let mut moved = frame.clone();
        moved[8..12].copy_from_slice(&px(9));
        assert_eq!(changed_rows(&moved, 8, &buf, stride, 2), Some((1, 2)));
    }

    #[test]
    fn writes_a_frame_of_the_published_size_as_it_is() {
        let frame: Vec<u8> = (0..16 * 3 * 4).map(|i| i as u8).collect();
        let mut buf = vec![0u8; frame.len()];
        write_rows(&frame, (16, 3), &mut buf, 16 * 4, 16, (0, 3));
        assert_eq!(buf, frame);
    }
}
