use memmap2::{MmapOptions, MmapRaw};
use std::{
    fs::File,
    io::{self, Read, Write},
    time::Instant,
};
use vmware_vgpu::native::Native;
use zerocopy::{FromBytes, Immutable, IntoBytes, KnownLayout};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;
const LIMIT: usize = 4 * 1024 * 1024;
const MAX_RANGES: usize = 128;

#[derive(Clone, Copy, Debug, FromBytes, IntoBytes, Immutable, KnownLayout)]
#[repr(C)]
struct Batch {
    magic: [u8; 4],
    version: u16,
    flags: u16,
    sequence: u64,
    range_count: u32,
    data_size: u32,
}

#[derive(Clone, Copy, Debug, FromBytes, IntoBytes, Immutable, KnownLayout)]
#[repr(C)]
struct Range {
    source: u32,
    target: u32,
    size: u32,
    resource: u32,
}

fn check_header(h: Batch, seq: u64, mapped: bool) -> Result<()> {
    if h.magic != *b"VGPU"
        || h.version != 1
        || h.sequence != seq
        || h.flags > 1
        || (h.flags == 1 && !mapped)
        || h.range_count as usize > MAX_RANGES
        || h.data_size as usize > LIMIT
    {
        return Err("批次头无效".into());
    }
    Ok(())
}

fn check_ranges(ranges: &[Range], source: usize, dest: usize) -> Result<usize> {
    let mut bytes = 0usize;
    for r in ranges {
        let n = r.size as usize;
        bytes += n;
        if r.resource != 1
            || n == 0
            || !(r.source | r.target | r.size).is_multiple_of(4)
            || (r.source as usize) + n > source
            || (r.target as usize) + n > dest
            || bytes > LIMIT
        {
            return Err("资源编号或更新范围无效".into());
        }
    }
    Ok(bytes)
}

fn read_batch(reader: &mut impl Read) -> Result<Option<Batch>> {
    let mut buf = [0u8; size_of::<Batch>()];
    if reader.read(&mut buf[..1])? == 0 {
        return Ok(None);
    }
    reader.read_exact(&mut buf[1..])?;
    Ok(Some(
        Batch::read_from_bytes(&buf).map_err(|_| "批次头截断")?,
    ))
}

fn process(
    reader: &mut impl Read,
    writer: &mut impl Write,
    stage: Option<MmapRaw>,
    side: u16,
) -> Result<()> {
    let frame = usize::from(side).pow(2) * 4;
    if frame == 0 || frame > LIMIT {
        return Err("测试尺寸应为 1 到 1024".into());
    }
    let mut dev = Native::open(side, side)?;
    let mut seq = 1;
    let mut data = vec![0; LIMIT];
    writer.write_all(b"RDY1")?;
    writer.flush()?;
    while let Some(h) = read_batch(reader)? {
        check_header(h, seq, stage.is_some())?;
        let mut ranges = vec![
            Range {
                source: 0,
                target: 0,
                size: 0,
                resource: 0
            };
            h.range_count as usize
        ];
        reader.read_exact(ranges.as_mut_bytes())?;
        let len = h.data_size as usize;
        let changed = check_ranges(&ranges, len, frame)?;
        if h.flags == 0 {
            reader.read_exact(&mut data[..len])?;
        } else if stage.as_ref().is_none_or(|s| s.len() < len) {
            return Err("共享区域不足".into());
        }
        let start = Instant::now();
        for r in ranges {
            let begin = r.source as usize;
            let end = begin + r.size as usize;
            let bytes = &mut data[begin..end];
            if h.flags == 1 {
                let shared = stage.as_ref().ok_or("缺少映射")?;
                // 发送方收到完成回复前不得复用该区间。只读取检查过的字节，映射地址不在进程之间传递。
                unsafe {
                    std::ptr::copy_nonoverlapping(
                        shared.as_ptr().add(begin),
                        bytes.as_mut_ptr(),
                        bytes.len(),
                    )
                }
            }
            dev.update(r.target as usize, bytes)?;
        }
        let result = dev.present()?;
        let elapsed = start.elapsed().as_nanos() as u64;
        writer.write_all(&seq.to_le_bytes())?;
        writer.write_all(&elapsed.to_le_bytes())?;
        writer.write_all(&(changed as u32).to_le_bytes())?;
        writer.write_all(&(result.len() as u32).to_le_bytes())?;
        writer.write_all(&result)?;
        writer.flush()?;
        seq += 1;
    }
    Ok(())
}

fn main() -> Result<()> {
    let mut args = std::env::args_os().skip(1);
    let side = args
        .next()
        .ok_or("缺少测试尺寸")?
        .to_string_lossy()
        .parse()?;
    let stage = if let Some(p) = args.next() {
        let file = File::open(p)?;
        if file.metadata()?.len() != LIMIT as u64 {
            return Err("暂存文件应为 4 MiB".into());
        }
        Some(MmapOptions::new().map_raw_read_only(&file)?)
    } else {
        None
    };
    process(
        &mut io::stdin().lock(),
        &mut io::stdout().lock(),
        stage,
        side,
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    fn sample() -> Batch {
        Batch {
            magic: *b"VGPU",
            version: 1,
            flags: 0,
            sequence: 1,
            range_count: 2,
            data_size: 8,
        }
    }
    #[test]
    fn sequence_and_capacity() {
        let h = sample();
        assert!(check_header(h, 1, false).is_ok());
        assert!(check_header(h, 2, false).is_err());
        assert!(
            check_header(
                Batch {
                    range_count: 129,
                    ..h
                },
                1,
                false
            )
            .is_err()
        );
        assert!(
            check_header(
                Batch {
                    data_size: u32::MAX,
                    ..h
                },
                1,
                false
            )
            .is_err()
        );
        assert!(check_header(Batch { flags: 1, ..h }, 1, false).is_err());
    }
    #[test]
    fn reject_broken_records() {
        let h = sample();
        assert_eq!(read_batch(&mut h.as_bytes()).unwrap().unwrap().sequence, 1);
        for n in 1..size_of::<Batch>() {
            assert!(read_batch(&mut &h.as_bytes()[..n]).is_err())
        }
    }
    #[test]
    fn bounds() {
        let r = Range {
            resource: 1,
            source: 0,
            target: 4,
            size: 4,
        };
        assert_eq!(check_ranges(&[r, r], 4, 8).unwrap(), 8);
        for wrong in [
            Range { resource: 0, ..r },
            Range { source: 4, ..r },
            Range { target: 8, ..r },
            Range { target: 1, ..r },
            Range {
                size: u32::MAX - 3,
                ..r
            },
        ] {
            assert!(check_ranges(&[r, wrong], 4, 8).is_err())
        }
    }
}
