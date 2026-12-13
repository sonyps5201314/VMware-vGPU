//! RGFX07 两端各自校验上游 Metal 对象及完整的栅栏、填充和拷贝指令流。
use reims_vgpu_graphics::{
    ops::{self, blit::*},
    wire::*,
};
use std::io::{Error, Result};
use zerocopy::FromBytes;

const QUEUE: u64 = (2 << RGFX_CONTEXT_OBJ_ID_SHIFT) + 1;
pub const INPUT: u64 = RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0x20000;
pub const OUTPUT: u64 = INPUT + 0x20000;
const LIMIT: u64 = 65536;

#[derive(Default)]
pub struct Table {
    buffers: Vec<RgfxBufferOverHostMemory>,
    fences: Vec<u64>,
    last: u64,
}

pub struct Span {
    pub id: u64,
    pub base: u64,
    pub offset: u32,
    pub len: u32,
}

fn require(ok: bool, msg: &'static str) -> Result<()> {
    if ok { Ok(()) } else { Err(Error::other(msg)) }
}

impl Table {
    fn unique(&self, id: u64) -> Result<()> {
        require(
            id > QUEUE && id >> RGFX_CONTEXT_OBJ_ID_SHIFT == 2 && id > self.last,
            "Metal 对象编号无效或重复",
        )
    }

    pub fn create(&mut self, data: &[u8]) -> Result<Option<RgfxBufferOverHostMemory>> {
        let (h, _) =
            RgfxMsgHeader::read_from_prefix(data).map_err(|_| Error::other("缺少创建头"))?;
        require(h.size as usize == data.len(), "创建长度不符")?;
        match h.r#type {
            RGFX_CMD_FENCE_CREATE => {
                let f = RgfxObjectCreate::read_from_bytes(data)
                    .map_err(|_| Error::other("无效栅栏"))?;
                self.unique(f.obj_id)?;
                require(
                    self.fences.len() < 8 && self.buffers.is_empty(),
                    "队列最多持有八个栅栏",
                )?;
                self.fences.push(f.obj_id);
                self.last = f.obj_id;
                Ok(None)
            }
            RGFX_CMD_BUFFER_OVER_HOST_MEMORY => {
                let b = RgfxBufferOverHostMemory::read_from_bytes(data)
                    .map_err(|_| Error::other("无效缓冲区"))?;
                self.unique(b.obj_id)?;
                require(
                    matches!(b.region_offset, INPUT | OUTPUT)
                        && b.length == LIMIT
                        && b.reserved_34 == 0
                        && self
                            .buffers
                            .iter()
                            .all(|other| other.region_offset != b.region_offset),
                    "缓冲区布局不符",
                )?;
                self.buffers.push(b);
                self.last = b.obj_id;
                Ok(Some(b))
            }
            _ => Err(Error::other("不支持该 Metal 对象")),
        }
    }

    pub fn release(&mut self, id: u64) -> Result<bool> {
        if let Some(i) = self.buffers.iter().position(|b| b.obj_id == id) {
            self.buffers.swap_remove(i);
            return Ok(true);
        }
        let i = self
            .fences
            .iter()
            .position(|&f| f == id)
            .ok_or_else(|| Error::other("未创建或已释放的对象"))?;
        self.fences.remove(i);
        Ok(false)
    }

    pub fn empty(&self) -> bool {
        self.fences.is_empty() && self.buffers.is_empty()
    }

    fn span(&self, id: u64, offset: u64, len: u64) -> Result<Span> {
        let b = self
            .buffers
            .iter()
            .find(|b| b.obj_id == id)
            .ok_or_else(|| Error::other("访问未绑定的 MTLBuffer"))?;
        require(
            len != 0
                && (offset | len).is_multiple_of(4)
                && offset.checked_add(len).is_some_and(|n| n <= b.length),
            "Metal 缓冲访问越界或未对齐",
        )?;
        Ok(Span {
            id,
            base: b.region_offset,
            offset: offset as u32,
            len: len as u32,
        })
    }

    pub fn blit(&mut self, seq: u64, cmd: &[u8]) -> Result<(u64, Option<Span>, Span)> {
        let (head, ops) = ops::RgfxCommandBuffer::read_from_prefix(cmd)
            .map_err(|_| Error::other("命令缓冲截断"))?;
        require(
            seq > 0
                && head.header.r#type == RGFX_CMD_COMMAND_BUFFER
                && head.header.seqno == seq
                && head.header.size as usize == cmd.len()
                && head.queue_obj_id == QUEUE
                && head.op_bytes == ops.len() as u64,
            "Metal 命令头错误",
        )?;
        self.unique(head.cb_obj_id)?;
        require(self.fences.len() == 8, "队列栅栏未就绪")?;
        let fence = self.fences[((seq - 1) % 8) as usize];
        let mut body = op(ops, ops::RGFX_OP_ENCODER_BEGIN_BLIT, 8)?;
        if seq > 8 {
            body = barrier(body, RGFX_OP_BLIT_WAIT_FOR_FENCE, fence)?;
        }
        let (src, dst, end) = match body.len() {
            64 => {
                let tail = op(body, RGFX_OP_BLIT_FILL_BUFFER, 40)?;
                let (fill, end) = RgfxBlitOpFillBuffer::read_from_prefix(tail)
                    .map_err(|_| Error::other("填充参数不完整"))?;
                require(fill.reserved_19 == [0; 7], "填充保留字段不符")?;
                (
                    None,
                    self.span(fill.buffer_obj_id, fill.range_location, fill.range_length)?,
                    end,
                )
            }
            72 => {
                let tail = op(body, RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER, 48)?;
                let (copy, end) = RgfxBlitOpCopyBufferToBuffer::read_from_prefix(tail)
                    .map_err(|_| Error::other("拷贝参数不完整"))?;
                require(
                    copy.source_buffer_obj_id != copy.destination_buffer_obj_id,
                    "要求两个不同的缓冲区",
                )?;
                let src = self.span(copy.source_buffer_obj_id, copy.source_offset, copy.size)?;
                let dst = self.span(
                    copy.destination_buffer_obj_id,
                    copy.destination_offset,
                    copy.size,
                )?;
                (Some(src), dst, end)
            }
            _ => {
                return Err(Error::other(format!(
                    "不支持的 Metal 操作长度 {}，命令长度 {}",
                    body.len(),
                    cmd.len()
                )));
            }
        };
        let end = barrier(end, RGFX_OP_BLIT_UPDATE_FENCE, fence)?;
        require(
            op(end, ops::RGFX_OP_ENCODER_END, 8)?.is_empty(),
            "操作尾部多余",
        )?;
        self.last = head.cb_obj_id;
        Ok((head.cb_obj_id, src, dst))
    }
}

fn op(data: &[u8], tag: u16, len: u32) -> Result<&[u8]> {
    let (head, tail) =
        ops::RgfxOpHeader::read_from_prefix(data).map_err(|_| Error::other("操作头截断"))?;
    require(
        head.tag == tag && head.len == len && head.flags == 0,
        "Metal 操作类型或长度不符",
    )?;
    Ok(tail)
}

fn barrier(data: &[u8], tag: u16, id: u64) -> Result<&[u8]> {
    let tail = op(data, tag, 16)?;
    require(tail.starts_with(&id.to_le_bytes()), "栅栏编号与编码器不符")?;
    Ok(&tail[8..])
}

#[cfg(test)]
mod tests {
    use super::*;
    use zerocopy::IntoBytes;

    fn header<T>(kind: u32, seqno: u64) -> RgfxMsgHeader {
        RgfxMsgHeader {
            r#type: kind,
            seqno,
            size: size_of::<T>() as u32,
        }
    }

    fn fill(seq: u64) -> Vec<u8> {
        let mut ops = Vec::new();
        let fence = (QUEUE + 1 + (seq - 1) % 8).to_le_bytes();
        let mut append = |tag, body: &[u8]| {
            let op = ops::RgfxOpHeader {
                tag,
                flags: 0,
                len: 8 + body.len() as u32,
            };
            ops.extend_from_slice(op.as_bytes());
            ops.extend_from_slice(body);
        };
        append(ops::RGFX_OP_ENCODER_BEGIN_BLIT, &[]);
        if seq > 8 {
            append(RGFX_OP_BLIT_WAIT_FOR_FENCE, &fence);
        }
        append(
            RGFX_OP_BLIT_FILL_BUFFER,
            RgfxBlitOpFillBuffer {
                buffer_obj_id: QUEUE + 9,
                range_length: LIMIT,
                ..Default::default()
            }
            .as_bytes(),
        );
        append(RGFX_OP_BLIT_UPDATE_FENCE, &fence);
        append(ops::RGFX_OP_ENCODER_END, &[]);
        let mut cmd = ops::RgfxCommandBuffer {
            header: header::<ops::RgfxCommandBuffer>(RGFX_CMD_COMMAND_BUFFER, seq),
            queue_obj_id: QUEUE,
            cb_obj_id: QUEUE + 9 + seq,
            op_bytes: ops.len() as u64,
        };
        cmd.header.size += ops.len() as u32;
        [cmd.as_bytes(), &ops].concat()
    }

    #[test]
    fn validates_fence_rotation_and_object_lifetime() -> Result<()> {
        let mut table = Table::default();
        for i in 1..=8 {
            let fence = RgfxObjectCreate {
                header: header::<RgfxObjectCreate>(RGFX_CMD_FENCE_CREATE, 0),
                obj_id: QUEUE + i,
            };
            assert!(table.create(fence.as_bytes())?.is_none());
            assert!(table.create(fence.as_bytes()).is_err());
        }
        let buffer = RgfxBufferOverHostMemory {
            header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
            obj_id: QUEUE + 9,
            length: LIMIT,
            region_offset: OUTPUT,
            ..Default::default()
        };
        assert!(table.create(buffer.as_bytes())?.is_some());
        assert!(table.span(QUEUE + 9, u64::MAX - 3, 8).is_err());
        assert!(table.span(QUEUE + 9, 1, 64).is_err());
        for i in 1..=17 {
            let cmd = fill(i);
            for at in [4, 8, 16, 32, 40, cmd.len() - 16, cmd.len() - 8] {
                let mut bad = cmd.clone();
                bad[at] ^= 1;
                assert!(table.blit(i, &bad).is_err());
            }
            if i > 8 {
                let mut bad = cmd.clone();
                bad[56] ^= 1;
                assert!(table.blit(i, &bad).is_err());
            }
            let (_, src, dst) = table.blit(i, &cmd)?;
            assert!(src.is_none());
            assert_eq!((dst.base, dst.len), (OUTPUT, LIMIT as u32));
            assert!(table.blit(i, &cmd).is_err());
        }
        assert!(table.release(QUEUE + 9)?);
        assert!(table.release(QUEUE + 9).is_err());
        assert!(table.blit(18, &fill(18)).is_err());
        for i in 1..=8 {
            assert!(!table.release(QUEUE + i)?);
        }
        assert!(table.empty());
        Ok(())
    }
}
