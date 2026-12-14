//! 每个活动队列只接收一条连续的建库消息。完整校验后才写入 Reims 的独立授权块。
use super::*;

const START: u64 = BULK_START + SLOTS as u64 * metal_wire::BULK_BYTES;
const BYTES: u64 = metal_wire::LIBRARY_LIMIT as u64;
const ACK: u64 = START + BYTES;

#[derive(Default)]
pub(super) struct Stream {
    bytes: Vec<u8>,
    total: usize,
    granted: bool,
}

impl Stream {
    pub(super) fn pending(&self) -> bool {
        self.total != 0
    }

    pub(super) fn accept(&mut self, data: &[u8]) -> Result<Option<Vec<u8>>> {
        let ([total, at], payload) =
            <[u32; 2]>::read_from_prefix(data).map_err(|_| "分块着色器库请求缺少长度或位置")?;
        let (total, at) = (total as usize, at as usize);
        if !(16385..=metal_wire::LIBRARY_LIMIT).contains(&total)
            || !total.is_multiple_of(8)
            || (self.pending() && self.total != total)
            || at != self.bytes.len()
            || at >= total
            || payload.len() != (total - at).min(SIZE)
        {
            return Err("着色器库分块不连续或长度错误".into());
        }
        if !self.pending() {
            let (header, _) =
                RgfxMsgHeader::read_from_prefix(payload).map_err(|_| "着色器库头丢失")?;
            if header.r#type != RGFX_CMD_LIBRARY_CREATE || header.size as usize != total {
                return Err("分块消息不是指定长度的建库命令".into());
            }
            self.total = total;
        }
        self.bytes.extend_from_slice(payload);
        if self.bytes.len() != self.total {
            return Ok(None);
        }
        self.total = 0;
        Ok(Some(std::mem::take(&mut self.bytes)))
    }

    pub(super) fn create(&mut self, device: &mut Native, data: &[u8]) -> Result<Vec<u8>> {
        let (lib, tail) = RgfxLibraryCreate::read_from_prefix(data).map_err(|_| "大库描述错误")?;
        let count = usize::try_from(lib.byte_length)?;
        let file = tail.get(..count).ok_or("大库数据不完整")?;
        if lib.byte_length > BYTES || ACK + 4096 > device.region_bytes {
            return Err("无可用的着色器库中转区域".into());
        }
        if !self.granted {
            let grant = RgfxBlockGrant {
                context: 2,
                offset: START,
                size: BYTES + 4096,
                ..Default::default()
            };
            device.control_post(RGFX_CMD_BLOCK_GRANT, &grant.as_bytes()[16..])?;
            self.granted = true;
        }
        // 本队列只有一个控制线程，收到拷贝确认和建库应答之后才会重用中转区域。
        device.counter(ACK).store(0, Ordering::Release);
        unsafe {
            ptr::copy_nonoverlapping(file.as_ptr(), device.base.add(START as usize), count);
        }
        let message = RgfxLibraryFromRegion {
            obj_id: lib.obj_id,
            region_offset: START,
            byte_length: lib.byte_length,
            total_length: lib.byte_length,
            ack_offset: ACK,
            ack_value: lib.obj_id,
            ..Default::default()
        };
        let reply = device.call(RGFX_CMD_LIBRARY_FROM_REGION, &message.as_bytes()[16..])?;
        if device.counter(ACK).load(Ordering::Acquire) != lib.obj_id {
            return Err("Reims 未确认拷贝当前着色器库".into());
        }
        device.trace(format_args!(
            "METAL_LIBRARY_REGION object={} bytes={count} parts={}",
            lib.obj_id,
            data.len().div_ceil(SIZE)
        ));
        Ok(reply)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn packet(n: usize, offset: usize) -> Vec<u8> {
        let mut data = vec![0; 8 + (n - offset).min(SIZE)];
        data[..4].copy_from_slice(&(n as u32).to_le_bytes());
        data[4..8].copy_from_slice(&(offset as u32).to_le_bytes());
        if offset == 0 {
            data[8..12].copy_from_slice(&RGFX_CMD_LIBRARY_CREATE.to_le_bytes());
            data[12..16].copy_from_slice(&(n as u32).to_le_bytes());
        }
        data
    }
    #[test]
    fn complete_library_uses_contiguous_chunks_only() -> Result<()> {
        let n = 2 * SIZE + 8;
        let mut s = Stream::default();
        assert!(!s.pending());
        assert!(s.accept(&packet(n, SIZE)).is_err());
        for bad in [SIZE + 1, 16384, metal_wire::LIBRARY_LIMIT + 8] {
            assert!(s.accept(&packet(bad, 0)).is_err());
        }
        let mut first = packet(n, 0);
        first[8] ^= 1;
        assert!(s.accept(&first).is_err());
        assert!(s.accept(&packet(n, 0))?.is_none());
        assert!(s.pending());
        assert!(s.accept(&packet(n, 0)).is_err());
        assert!(s.accept(&packet(n + 8, SIZE)).is_err());
        assert!(s.accept(&packet(n, 2 * SIZE)).is_err());
        assert!(s.accept(&packet(n, SIZE))?.is_none());
        let last = packet(n, 2 * SIZE);
        assert!(s.accept(&last[..last.len() - 1]).is_err());
        assert_eq!(s.accept(&last)?.unwrap().len(), n);
        assert!(!s.pending());
        assert_eq!(s.accept(&packet(SIZE, 0))?.unwrap().len(), SIZE);
        Ok(())
    }
}
