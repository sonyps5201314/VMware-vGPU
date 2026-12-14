//! 只接受刚完成的整张 BGRA8 颜色附件。表面坐标与 VMware 的显存地址无关。
use super::*;

#[derive(Clone, Copy, Debug)]
pub(super) struct Source {
    pub texture: u64,
    pub buffer: u64,
    pub bytes: u32,
    pub width: u32,
    pub height: u32,
    pub seq: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, FromBytes, IntoBytes, zerocopy::Immutable)]
struct Request {
    buffer: u64,
    offset: u32,
    bytes: u32,
    texture: u64,
    width: u32,
    height: u32,
    state: Stamp,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, FromBytes, IntoBytes, zerocopy::Immutable)]
struct Stamp {
    entry: u64,
    version: u32,
    owner: u32,
    transaction: u32,
    entries: u32,
    generation: u32,
    checksum: u32,
    screen_width: u32,
    screen_height: u32,
    stride: u32,
    flushes: u32,
}
const _: () = assert!(size_of::<Request>() == 80);

impl Request {
    fn parse(input: &[u8], src: Source, shared: bool) -> Result<(Self, Vec<RgfxColorEntry>)> {
        let (r, tail) = Self::read_from_prefix(input).map_err(|_| "显示输出头不完整")?;
        if r.offset != 0
            || r.buffer != src.buffer
            || r.texture != src.texture
            || r.bytes != src.bytes
            || r.width != src.width
            || r.height != src.height
            || !r.state.valid()
            || r.width == 0
            || r.height == 0
            || r.width > r.state.screen_width
            || r.height > r.state.screen_height
            || r.bytes != (r.width * 4).next_multiple_of(256) * r.height
        {
            return Err("显示尺寸、来源或回读对象不符".into());
        }
        if shared {
            if !tail.is_empty()
                || r.width != r.state.screen_width
                || r.height != r.state.screen_height
            {
                return Err("共享主屏只接受整屏颜色附件，不允许覆盖控制表".into());
            }
            Ok((r, Vec::new()))
        } else {
            Ok((r, r.state.decode(tail)?))
        }
    }
}
impl Stamp {
    fn storage(&self) -> (u32, u32) {
        (
            self.screen_width.next_multiple_of(64),
            self.screen_height.next_multiple_of(2),
        )
    }
    fn valid(&self) -> bool {
        self.version == 1
            && self.entry != 0
            && self.owner >= 2
            && self.generation != 0
            && self.transaction != 0
            && self.flushes > 0
            && (2..=1024).contains(&self.entries)
            && (1..=4096).contains(&self.screen_width)
            && (1..=4096).contains(&self.screen_height)
            && (self.screen_width * 4..=65536).contains(&self.stride)
            && self.stride.is_multiple_of(4)
            && self.storage().0 * self.storage().1 * 4 <= metal_wire::SURFACE_BYTES as u32
    }
    fn same_table(&self, old: &Self) -> bool {
        self.entry == old.entry
            && self.owner == old.owner
            && self.generation == old.generation
            && self.transaction == old.transaction
            && self.checksum == old.checksum
            && self.entries == old.entries
            && self.screen_width == old.screen_width
            && self.screen_height == old.screen_height
            && self.stride == old.stride
    }
    fn decode(&self, tail: &[u8]) -> Result<Vec<RgfxColorEntry>> {
        let r = self;
        if !self.valid() || tail.len() != self.entries as usize * 16 {
            return Err("显示控制数据无效".into());
        }
        let mut entries = Vec::with_capacity(r.entries as usize);
        let mut hash = 2166136261u32;
        for (i, bytes) in tail.as_chunks::<16>().0.iter().enumerate() {
            let row = RgfxColorEntry::read_from_bytes(bytes).map_err(|_| "显示颜色记录无效")?;
            let value = f32::from_bits(row.x);
            let expected = i as f64 / f64::from(r.entries - 1);
            if row.x != row.y
                || row.x != row.z
                || row.w != 0
                || !(0.0..=1.0).contains(&value)
                || (f64::from(value) - expected).abs() > f64::from(f32::EPSILON)
                || (i == 0 && value != 0.0)
                || (i + 1 == r.entries as usize && value != 1.0)
            {
                return Err("当前只接收未经其他显示设备校正的线性表".into());
            }
            hash = (hash ^ row.x).wrapping_mul(16777619);
            entries.push(row);
        }
        if hash != r.checksum {
            return Err("颜色表摘要不符".into());
        }
        Ok(entries)
    }

    fn compatible(&self, old: &Self) -> bool {
        self.entry == old.entry
            && self.owner == old.owner
            && self.flushes >= old.flushes
            && (self.generation > old.generation
                || (self.generation == old.generation
                    && self.entries == old.entries
                    && self.transaction == old.transaction
                    && self.checksum == old.checksum))
    }
}

// 每个发布会话只有一个主屏。原生设备始终留在自己的线程中，图形队列只传递其完整的独立颜色附件。
use std::sync::mpsc::{self, SyncSender};

enum Work {
    Set(
        Stamp,
        Vec<RgfxColorEntry>,
        SyncSender<std::result::Result<u64, String>>,
    ),
    Show(
        Stamp,
        Vec<u8>,
        SyncSender<std::result::Result<(Vec<u8>, u64), String>>,
    ),
}

#[derive(Clone)]
pub struct OutputLink(SyncSender<Work>);

impl OutputLink {
    pub fn start() -> Result<(Self, std::thread::JoinHandle<()>)> {
        let (tx, rx) = mpsc::sync_channel(1);
        let worker = std::thread::Builder::new()
            .name("primary-output".into())
            .spawn(move || {
                let mut screen = Screen::default();
                while let Ok(job) = rx.recv() {
                    match job {
                        Work::Set(state, entries, reply) => {
                            let result = screen.set(state, &entries).map_err(|e| e.to_string());
                            let _ = reply.send(result);
                        }
                        Work::Show(state, pixels, reply) => {
                            let result = screen.show(state, &pixels).map_err(|e| e.to_string());
                            let _ = reply.send(result);
                        }
                    }
                }
            })?;
        Ok((Self(tx), worker))
    }

    pub fn program(&self, data: &[u8]) -> Result<[u8; 24]> {
        let (state, tail) = Stamp::read_from_prefix(data).map_err(|_| "主屏状态头不完整")?;
        let entries = state.decode(tail)?;
        let (reply, rx) = mpsc::sync_channel(1);
        self.0
            .send(Work::Set(state, entries, reply))
            .map_err(|_| "主屏线程不在线")?;
        let ack = rx.recv()??;
        let mut response = [0; 24];
        response[..8].copy_from_slice(&state.entry.to_le_bytes());
        response[8..12].copy_from_slice(&state.generation.to_le_bytes());
        response[12..16].copy_from_slice(&state.checksum.to_le_bytes());
        response[16..].copy_from_slice(&ack.to_le_bytes());
        Ok(response)
    }

    fn show(&self, state: Stamp, raw: &[u8]) -> Result<(Vec<u8>, u64)> {
        let (reply, rx) = mpsc::sync_channel(1);
        self.0
            .send(Work::Show(state, raw.to_vec(), reply))
            .map_err(|_| "主屏线程不在线")?;
        Ok(rx.recv()??)
    }
}

#[derive(Default)]
struct Screen {
    device: Option<Native>,
    state: Option<Stamp>,
    ack: u64,
}

impl Screen {
    fn set(&mut self, state: Stamp, entries: &[RgfxColorEntry]) -> Result<u64> {
        if let Some(old) = self.state
            && (!state.compatible(&old) || state.same_table(&old))
        {
            return Err("主屏配置重复或回退".into());
        }
        let size = state.storage();
        if self
            .device
            .as_ref()
            .is_none_or(|d| (d.width, d.height) != size)
        {
            self.device = None;
            self.device = Some(Native::open_display(size.0 as u16, size.1 as u16)?);
        }
        let display = self.device.as_mut().ok_or("主屏未创建")?;
        self.ack = display.set_display_color(state.transaction, entries)?;
        self.state = Some(state);
        eprintln!(
            "OUTPUT_CONTROL entry={} owner={} generation={} transaction={} entries={} hash={} flushes={} screen_w={} screen_h={} stride={} storage_w={} storage_h={} parts={} ack={}",
            state.entry,
            state.owner,
            state.generation,
            state.transaction,
            state.entries,
            state.checksum,
            state.flushes,
            state.screen_width,
            state.screen_height,
            state.stride,
            size.0,
            size.1,
            state.entries.div_ceil(RGFX_COLOR_PART_ENTRIES),
            self.ack
        );
        Ok(self.ack)
    }

    fn show(&mut self, stamp: Stamp, raw: &[u8]) -> Result<(Vec<u8>, u64)> {
        let state = self.state.ok_or("主屏颜色尚未提交")?;
        let display = self.device.as_mut().ok_or("主屏设备已撤销")?;
        if !stamp.same_table(&state)
            || stamp.flushes < state.flushes
            || raw.len() != display.width as usize * state.screen_height as usize * 4
        {
            return Err("图层未对应当前主屏或颜色代次".into());
        }
        display.update(0, raw)?;
        self.state = Some(stamp);
        Ok((display.read_scanout()?, self.ack))
    }
}

#[derive(Default)]
pub(super) struct Display {
    output: Option<Native>,
    last: Option<Stamp>,
    serial: u64,
    ack: u64,
}

impl Display {
    pub(super) fn render(
        &mut self,
        host: &Native,
        pool: &Pool,
        src: Source,
        input: &[u8],
    ) -> Result<Vec<u8>> {
        let (r, entries) = Request::parse(input, src, host.output_link.is_some())?;
        let state = r.state;
        let n = r.bytes as usize;
        let at = pool.layer_range(true, r.buffer, 0, n)?;
        if self.last.is_some_and(|last| !state.compatible(&last)) || self.serial >= src.seq {
            return Err("显示状态回退或重复提交".into());
        }
        // 设备层以 16 像素为宽度步长。由行跨度确定 GPU 工作宽度，不能截掉可见区的末列。
        let pitch = (r.width * 4).next_multiple_of(256);
        let start = Instant::now();
        // 数据只来自刚完成的纹理读回，整幅图在提交新命令前已复制给显示线程。
        let raw = unsafe { std::slice::from_raw_parts(host.base.add(at), n) };
        let mut pixels = if let Some(link) = &host.output_link {
            let (pixels, ack) = link.show(state, raw)?;
            self.ack = ack;
            pixels
        } else {
            let size = (pitch / 4, r.height.next_multiple_of(2));
            let rebuild = self
                .output
                .as_ref()
                .is_none_or(|d| (d.width, d.height) != size);
            if rebuild {
                self.output = None;
                self.output = Some(Native::open_display(size.0 as u16, size.1 as u16)?);
            }
            let display = self.output.as_mut().ok_or("显示输出未创建")?;
            let changed = rebuild
                || self
                    .last
                    .is_none_or(|last| state.generation != last.generation);
            display.update(0, raw)?;
            if changed {
                self.ack = display.set_display_color(state.transaction, &entries)?;
                host.trace(format_args!("OUTPUT_TABLE entry={} owner={} generation={} transaction={} entries={} hash={} parts={} ack={}",
               state.entry,state.owner,state.generation,state.transaction,state.entries,state.checksum,state.entries.div_ceil(RGFX_COLOR_PART_ENTRIES),self.ack));
            }
            display.read_scanout()?
        };
        pixels.truncate(n);
        if pixels.len() != n {
            return Err("显示回读不足一帧".into());
        }
        let visible = r.width as usize * 4;
        // 原生显示器不保存窗口透明度，保留颜色附件的 alpha 和行尾填充。
        for (line, original) in pixels
            .chunks_exact_mut(pitch as usize)
            .zip(raw.chunks_exact(pitch as usize))
        {
            for at in (3..visible).step_by(4) {
                line[at] = original[at];
            }
            line[visible..].copy_from_slice(&original[visible..]);
        }
        self.last = Some(state);
        self.serial = src.seq;
        host.trace(format_args!("OUTPUT_FRAME entry={} owner={} generation={} transaction={} hash={} flushes={} screen_w={} screen_h={} stride={} seq={} texture={} buffer={} width={} height={} pitch={} bytes={} ack={} elapsed_us={}",
            state.entry,state.owner,state.generation,state.transaction,state.checksum,state.flushes,state.screen_width,state.screen_height,state.stride,src.seq,r.texture,r.buffer,r.width,r.height,pitch,n,self.ack,start.elapsed().as_micros()));
        Ok(pixels)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn sample() -> (Source, Request, Vec<u8>) {
        let src = Source {
            texture: 79,
            buffer: 99,
            width: 2059,
            height: 1372,
            bytes: 8448 * 1372,
            seq: 9,
        };
        let mut r = Request {
            texture: src.texture,
            buffer: src.buffer,
            width: src.width,
            height: src.height,
            bytes: src.bytes,
            offset: 0,
            state: Stamp {
                entry: 4294968700,
                version: 1,
                owner: 203,
                transaction: 4,
                entries: 1024,
                generation: 1,
                checksum: 2166136261,
                screen_width: 2059,
                screen_height: 1372,
                stride: 8256,
                flushes: 5,
            },
        };
        let mut tail = Vec::new();
        for i in 0..1024 {
            let v = (i as f32 * (1.0 / 1023.0)).to_bits();
            r.state.checksum = (r.state.checksum ^ v).wrapping_mul(16777619);
            tail.extend_from_slice([v, v, v, 0].as_bytes());
        }
        (src, r, tail)
    }
    #[test]
    fn controller_must_program_a_matching_mode_before_rendering() -> Result<()> {
        let (_, r, tail) = sample();
        let mut state = r.state;
        state.screen_width = 128;
        state.screen_height = 96;
        state.stride = 512;
        let (link, worker) = OutputLink::start()?;
        let frame = vec![255; 128 * 96 * 4];
        assert!(link.show(state, &frame).is_err());
        let command = [state.as_bytes(), tail.as_slice()].concat();
        let ack = link.program(&command)?;
        assert_eq!(u64::from_le_bytes(ack[0..8].try_into()?), state.entry);
        assert!(link.program(&command).is_err());
        let second = link.clone();
        assert!(second.show(Stamp { owner: 3, ..state }, &frame).is_err());
        assert!(link.show(state, &frame[4..]).is_err());
        let a = link.show(state, &frame)?;
        assert_eq!(a.0, frame);
        let black = [0u8, 0, 0, 255].repeat(128 * 96);
        let b = second.show(
            Stamp {
                flushes: 9,
                ..state
            },
            &black,
        )?;
        assert_eq!(b.0, black);
        assert_eq!(a.1, b.1);
        assert!(link.show(state, &frame).is_err());
        drop(link);
        drop(second);
        worker.join().expect("显示线程应正常回收");
        Ok(())
    }

    #[test]
    fn committed_table_is_bound_to_surface_and_process() {
        let (src, r, tail) = sample();
        let packet = |r: Request| [r.as_bytes(), tail.as_slice()].concat();
        assert!(Request::parse(&packet(r), src, false).is_ok());

        assert!(Request::parse(r.as_bytes(), src, true).is_ok());
        assert!(Request::parse(&packet(r), src, true).is_err());
        for bad in [
            Request { width: 2048, ..r },
            Request { offset: 4, ..r },
            Request { buffer: 79, ..r },
            Request { texture: 0, ..r },
        ] {
            assert!(Request::parse(&packet(bad), src, false).is_err());
        }
        let state = r.state;
        for bad in [
            Stamp {
                entries: 1025,
                ..state
            },
            Stamp {
                stride: 8192,
                ..state
            },
            Stamp {
                checksum: 0,
                ..state
            },
            Stamp {
                screen_width: 2048,
                ..state
            },
            Stamp { owner: 0, ..state },
            Stamp {
                generation: 0,
                ..state
            },
            Stamp {
                transaction: 0,
                ..state
            },
            Stamp {
                flushes: 0,
                ..state
            },
        ] {
            assert!(Request::parse(&packet(Request { state: bad, ..r }), src, false).is_err());
        }
        let mut bad = packet(r);
        bad[80 + 16 * 500 + 7] ^= 1;
        assert!(Request::parse(&bad, src, false).is_err());
        for n in [0, 79, 80, bad.len() - 1] {
            assert!(Request::parse(&bad[..n], src, false).is_err());
        }
        let r = r.state;
        assert!(r.compatible(&r));
        for bad in [
            Stamp { owner: 3, ..r },
            Stamp { entry: 42, ..r },
            Stamp { generation: 0, ..r },
            Stamp { flushes: 4, ..r },
            Stamp {
                transaction: 2,
                ..r
            },
            Stamp { checksum: 1, ..r },
        ] {
            assert!(!bad.compatible(&r));
        }
    }
}
