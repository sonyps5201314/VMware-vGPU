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
    fn parse(input: &[u8], src: Source) -> Result<(Self, Vec<RgfxColorEntry>)> {
        let (r, tail) = Self::read_from_prefix(input).map_err(|_| "显示输出头不完整")?;
        if r.version != 1
            || r.entry == 0
            || r.owner < 2
            || r.generation == 0
            || r.transaction == 0
            || r.flushes == 0
            || !(2..=1024).contains(&r.entries)
            || tail.len() != 16 * r.entries as usize
            || !(1..=4096).contains(&r.screen_width)
            || !(1..=4096).contains(&r.screen_height)
            || !(4 * r.screen_width..=65536).contains(&r.stride)
            || !r.stride.is_multiple_of(4)
            || r.offset != 0
            || r.buffer != src.buffer
            || r.texture != src.texture
            || r.bytes != src.bytes
            || r.width != src.width
            || r.height != src.height
            || r.width == 0
            || r.height == 0
            || r.width > r.screen_width
            || r.height > r.screen_height
            || r.bytes != (r.width * 4).next_multiple_of(256) * r.height
        {
            return Err("显示尺寸、来源或回读对象不符".into());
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
        Ok((r, entries))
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

#[derive(Default)]
pub(super) struct Display {
    output: Option<Native>,
    last: Option<Request>,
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
        let (r, entries) = Request::parse(input, src)?;
        let n = r.bytes as usize;
        let at = pool.layer_range(true, r.buffer, 0, n)?;
        if self.last.is_some_and(|last| !r.compatible(&last)) || self.serial >= src.seq {
            return Err("显示状态回退或重复提交".into());
        }
        // 设备层以 16 像素为宽度步长。由行跨度确定 GPU 工作宽度，不能截掉可见区的末列。
        let pitch = (r.width * 4).next_multiple_of(256);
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
        let changed = rebuild || self.last.is_none_or(|last| r.generation != last.generation);
        let start = Instant::now();
        // 当前命令已经完成，下一条还未受理。原缓冲始终由这个队列独占。
        let raw = unsafe { std::slice::from_raw_parts(host.base.add(at), n) };
        display.update(0, raw)?;
        if changed {
            self.ack = display.set_display_color(r.transaction, &entries)?;
            host.trace(format_args!("OUTPUT_TABLE entry={} owner={} generation={} transaction={} entries={} hash={} parts={} ack={}",
               r.entry,r.owner,r.generation,r.transaction,r.entries,r.checksum,r.entries.div_ceil(RGFX_COLOR_PART_ENTRIES),self.ack));
        }
        let mut pixels = display.read_scanout()?;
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
        self.last = Some(r);
        self.serial = src.seq;
        host.trace(format_args!("OUTPUT_FRAME entry={} owner={} generation={} transaction={} hash={} flushes={} screen_w={} screen_h={} stride={} seq={} texture={} buffer={} width={} height={} pitch={} bytes={} ack={} elapsed_us={}",
            r.entry,r.owner,r.generation,r.transaction,r.checksum,r.flushes,r.screen_width,r.screen_height,r.stride,src.seq,r.texture,r.buffer,r.width,r.height,pitch,n,self.ack,start.elapsed().as_micros()));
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
        };
        let mut tail = Vec::new();
        for i in 0..1024 {
            let v = (i as f32 * (1.0 / 1023.0)).to_bits();
            r.checksum = (r.checksum ^ v).wrapping_mul(16777619);
            tail.extend_from_slice([v, v, v, 0].as_bytes());
        }
        (src, r, tail)
    }
    #[test]
    fn committed_table_is_bound_to_surface_and_process() {
        let (src, r, tail) = sample();
        let packet = |r: Request| [r.as_bytes(), tail.as_slice()].concat();
        assert!(Request::parse(&packet(r), src).is_ok());
        for bad in [
            Request { width: 2048, ..r },
            Request { offset: 4, ..r },
            Request { entries: 1025, ..r },
            Request { stride: 8192, ..r },
            Request { buffer: 79, ..r },
            Request { texture: 0, ..r },
            Request { checksum: 0, ..r },
            Request {
                screen_width: 2048,
                ..r
            },
            Request { owner: 0, ..r },
            Request { generation: 0, ..r },
            Request {
                transaction: 0,
                ..r
            },
            Request { flushes: 0, ..r },
        ] {
            assert!(Request::parse(&packet(bad), src).is_err());
        }
        let mut bad = packet(r);
        bad[80 + 16 * 500 + 7] ^= 1;
        assert!(Request::parse(&bad, src).is_err());
        for n in [0, 79, 80, bad.len() - 1] {
            assert!(Request::parse(&bad[..n], src).is_err());
        }
        assert!(r.compatible(&r));
        for bad in [
            Request { owner: 3, ..r },
            Request { entry: 42, ..r },
            Request { generation: 0, ..r },
            Request { flushes: 4, ..r },
            Request {
                transaction: 2,
                ..r
            },
            Request { checksum: 1, ..r },
        ] {
            assert!(!bad.compatible(&r));
        }
    }
}
