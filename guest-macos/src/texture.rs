use crate::{draw, frames};
use std::{ffi::OsString, fs::File, io::Read};

pub struct Stream {
    source: Option<File>,
    previous: Vec<u8>,
    pub count: u32,
}

fn dirty(old: &[u8], new: &[u8]) -> [u16; 4] {
    if old.is_empty() {
        return draw::FULL;
    }
    let side = draw::SIDE as usize;
    let (mut left, mut top, mut right, mut bottom) = (side, side, 0, 0);
    for (i, (a, b)) in old
        .as_chunks::<4>()
        .0
        .iter()
        .zip(new.as_chunks::<4>().0)
        .enumerate()
    {
        if a != b {
            let (x, y) = (i % side, i / side);
            left = left.min(x);
            top = top.min(y);
            right = right.max(x + 1);
            bottom = bottom.max(y + 1);
        }
    }
    if right == 0 {
        [0; 4]
    } else {
        [
            left as u16,
            top as u16,
            (right - left) as u16,
            (bottom - top) as u16,
        ]
    }
}

impl Stream {
    pub fn open(path: Option<OsString>) -> Result<Self, Box<dyn std::error::Error>> {
        let source = path.map(File::open).transpose()?;
        let count = if let Some(f) = &source {
            let n = f.metadata()?.len();
            let size = draw::IMAGE_BYTES as u64;
            if !n.is_multiple_of(size) || !(1..=u64::from(draw::STREAM_LIMIT)).contains(&(n / size))
            {
                return Err("输入必须是 1 到 1024 帧连续的 128×128 BGRA8 原始数据".into());
            }
            (n / size) as u32
        } else {
            frames::COUNT
        };
        Ok(Self {
            source,
            count,
            previous: Vec::new(),
        })
    }

    pub fn batch(&mut self, seq: u64, seed: u8) -> std::io::Result<(Vec<u8>, [u8; 8])> {
        let index = (seq - 5) as u32;
        let mut image = vec![0; draw::IMAGE_BYTES];
        if let Some(f) = &mut self.source {
            f.read_exact(&mut image)?;
        } else {
            for (i, px) in image.as_chunks_mut::<4>().0.iter_mut().enumerate() {
                *px = frames::reference(
                    seed,
                    index,
                    (i as u64 % draw::SIDE) as u16,
                    (i as u64 / draw::SIDE) as u16,
                )
            }
        }
        let rect = dirty(&self.previous, &image);
        let [x, y, w, h] = rect.map(usize::from);
        let hash = draw::digest(image.iter().copied());
        if self.source.is_none() {
            assert_eq!(rect, frames::bounds(index));
            assert_eq!(hash, frames::sample(seed, index));
        }
        let n = draw::payload_len(rect).expect("本地计算的更新矩形");
        let packet = crate::encoder::texture(seq, rect)?;
        let len = packet.len();
        let mut batch = Vec::with_capacity(8 + len + n);
        batch.extend(frames::header(rect));
        for row in y..y + h {
            let base = (row * draw::SIDE as usize + x) * 4;
            batch.extend_from_slice(&image[base..base + w * 4]);
        }
        batch.extend_from_slice(&packet[..len]);
        self.previous = image;
        println!(
            "纹理帧 {} 区域 {rect:?} 上传 {n} 字节 命令 {len} 字节 摘要 {hash:016x}",
            index + 1
        );
        Ok((batch, hash.to_le_bytes()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn bounds_include_alpha_and_bottom_edge() {
        let old = vec![0; draw::IMAGE_BYTES];
        assert_eq!(dirty(&[], &old), draw::FULL);
        assert_eq!(dirty(&old, &old), [0; 4]);
        let mut new = old.clone();
        new[draw::IMAGE_BYTES - 1] = 1;
        assert_eq!(dirty(&old, &new), [127, 127, 1, 1]);
        new[4 * (7 * 128 + 5)] = 1;
        assert_eq!(dirty(&old, &new), [5, 7, 123, 121]);
        assert_eq!(draw::payload_len([127, 127, 2, 1]), None);
        assert_eq!(draw::payload_len([0, 0, 0, 1]), None);
    }
}
