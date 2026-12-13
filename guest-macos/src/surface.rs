use crate::draw;
use std::io::{self, Read};

#[derive(Default)]
pub struct Surface {
    pixels: Vec<u8>,
    pending: Vec<u8>,
}

impl Surface {
    pub fn checksum(&self) -> u64 {
        draw::digest(self.pixels.iter().copied())
    }

    pub fn read(&mut self, src: &mut impl Read, expected: u64) -> io::Result<(&[u8], usize)> {
        let mut head = [0; 8];
        src.read_exact(&mut head)?;
        let rect = std::array::from_fn(|i| u16::from_le_bytes([head[2 * i], head[2 * i + 1]]));
        let n = draw::payload_len(rect).ok_or_else(|| io::Error::other("回传范围越界"))?;
        if self.pixels.is_empty() && rect != draw::FULL {
            return Err(io::Error::other("第一帧缺少完整的 GPU 回读"));
        }
        if n > 0 {
            // 短读或校验失败时，当前显示帧保持不变。
            self.pending.resize(draw::IMAGE_BYTES, 0);
            if rect != draw::FULL {
                self.pending.copy_from_slice(&self.pixels);
            }
            let [x, y, w, h] = rect.map(usize::from);
            for row in y..y + h {
                let pos = (row * draw::SIDE as usize + x) * 4;
                src.read_exact(&mut self.pending[pos..pos + w * 4])?;
            }
        }
        let candidate = if n > 0 { &self.pending } else { &self.pixels };
        if draw::digest(candidate.iter().copied()) != expected {
            return Err(io::Error::other("回传图像与 GPU 完成消息不符"));
        }
        if n > 0 {
            std::mem::swap(&mut self.pixels, &mut self.pending);
        }
        Ok((&self.pixels, n))
    }
}

pub fn sheet(frames: &[Vec<u8>]) -> io::Result<Vec<u8>> {
    if frames.len() != 6 || frames.iter().any(|p| p.len() != draw::IMAGE_BYTES) {
        return Err(io::Error::other("预览需要六张完整图像"));
    }
    let side = draw::SIDE as usize;
    let size = 6 * draw::IMAGE_BYTES;
    let mut bmp = vec![0; 54];
    bmp[0..2].copy_from_slice(b"BM");
    for (at, n) in [
        (2, 54 + size),
        (10, 54),
        (14, 40),
        (18, 3 * side),
        (22, 2 * side),
        (34, size),
    ] {
        bmp[at..at + 4].copy_from_slice(&(n as u32).to_le_bytes());
    }
    bmp[26] = 1;
    bmp[28] = 32;
    for band in frames.as_chunks::<3>().0.iter().rev() {
        for y in (0..side).rev() {
            for frame in band {
                bmp.extend_from_slice(&frame[y * side * 4..(y + 1) * side * 4]);
            }
        }
    }
    Ok(bmp)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::region;
    #[test]
    fn incomplete_and_wrong_frames_do_not_swap() {
        let mut screen = Surface::default();
        assert!(screen.read(&mut &[0u8; 8][..], 0).is_err());
        let mut a = vec![7; draw::IMAGE_BYTES];
        let mut src = Vec::new();
        region::append(&a, draw::FULL, &mut src);
        let hash = draw::digest(a.iter().copied());
        assert_eq!(screen.read(&mut &src[..], hash).unwrap().0, a);
        *a.last_mut().unwrap() = 9;
        src.clear();
        region::append(&a, [127, 127, 1, 1], &mut src);
        assert!(screen.read(&mut &src[..11], hash).is_err());
        assert!(screen.read(&mut &src[..], hash).is_err());
        assert_eq!(screen.read(&mut &[0u8; 8][..], hash).unwrap().1, 0);
        let expected = draw::digest(a.iter().copied());
        assert_eq!(screen.read(&mut &src[..], expected).unwrap().0, a);
        src[4] = 2;
        assert!(screen.read(&mut &src[..], expected).is_err());
    }
}
