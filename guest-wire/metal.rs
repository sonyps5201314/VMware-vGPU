//! RGFX07 的缓冲区、私有纹理和单颜色附件渲染命令校验。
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
    texture: Option<u64>,
    initialized: bool,
    pub clears: u64,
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
        if self.texture == Some(id) {
            self.texture = None;
            self.initialized = false;
            return Ok(false);
        }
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
        self.fences.is_empty() && self.buffers.is_empty() && self.texture.is_none()
    }

    pub fn create_texture(&mut self, data: &[u8]) -> Result<()> {
        let t =
            RgfxTextureCreate::read_from_bytes(data).map_err(|_| Error::other("纹理描述截断"))?;
        self.unique(t.obj_id)?;
        let addr = RGFX_CONTEXT_VA_BASE + 2 * RGFX_CONTEXT_VA_SPAN;
        require(
            t.header.r#type == RGFX_CMD_TEXTURE_CREATE
                && t.header.size as usize == data.len()
                && self.texture.is_none()
                && self.buffers.len() == 2
                && self.fences.len() == 8
                && t.resource_id == 1
                && t.heap_obj_id == 0
                && t.heap_offset == 0
                && (addr..=addr + RGFX_CONTEXT_VA_SPAN - LIMIT).contains(&t.gpu_address)
                && t.gpu_address.is_multiple_of(4096),
            "纹理资源或地址不符",
        )?;
        let expected = RgfxTextureDescriptor {
            pixel_format: 80,
            texture_type: 2,
            width: 128,
            height: 128,
            depth: 1,
            mipmap_level_count: 1,
            array_length: 1,
            sample_count: 1,
            usage: 5,
            options: 32,
            swizzle: 0x05040302,
            reserved_2c: 0,
        };
        if t.desc != expected {
            return Err(Error::other(format!(
                "预期 128×128 BGRA8 私有纹理，收到 {:?}",
                t.desc
            )));
        }
        self.last = t.obj_id;
        self.texture = Some(t.obj_id);
        self.initialized = false;
        Ok(())
    }

    fn texture_pass<'a>(&self, mut body: &'a [u8]) -> Result<(Option<Span>, Span, &'a [u8])> {
        let texture = self
            .texture
            .ok_or_else(|| Error::other("纹理尚未创建或已释放"))?;
        let src = if body.len() == 248 {
            let tail = op(body, RGFX_OP_BLIT_COPY_BUFFER_TO_TEXTURE, 112)?;
            let (copy, rest) = RgfxBlitOpCopyBufferToTexture::read_from_prefix(tail)
                .map_err(|_| Error::other("纹理上传不完整"))?;
            let (w, h) = (copy.source_size_width, copy.source_size_height);
            require(
                (1..=128).contains(&w)
                    && (1..=128).contains(&h)
                    && copy.destination_origin_x <= 128 - w
                    && copy.destination_origin_y <= 128 - h
                    && (self.initialized || (w, h) == (128, 128)),
                "纹理更新越界或首帧不完整",
            )?;
            let pitch = (w * 4).next_multiple_of(256);
            require(
                copy.destination_texture_obj_id == texture
                    && copy.destination_slice == 0
                    && copy.destination_level == 0
                    && copy.destination_origin_z == 0
                    && copy.source_size_depth == 1
                    && copy.source_offset == 0
                    && copy.source_bytes_per_row == pitch
                    && copy.source_bytes_per_image == pitch * h,
                "纹理上传层、步长或对象错误",
            )?;
            body = rest;
            let span = self.span(copy.source_buffer_obj_id, 0, pitch * h)?;
            require(span.base == INPUT, "纹理输入缓冲区错误")?;
            Some(span)
        } else {
            require(self.initialized, "禁止读回未初始化的纹理")?;
            None
        };
        let tail = op(body, RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER, 112)?;
        let (copy, end) = RgfxBlitOpCopyTextureToBuffer::read_from_prefix(tail)
            .map_err(|_| Error::other("纹理回读不完整"))?;
        require(
            copy == RgfxBlitOpCopyTextureToBuffer {
                source_texture_obj_id: texture,
                destination_buffer_obj_id: copy.destination_buffer_obj_id,
                source_size_width: 128,
                source_size_height: 128,
                source_size_depth: 1,
                destination_bytes_per_row: 512,
                destination_bytes_per_image: LIMIT,
                ..Default::default()
            },
            "纹理回读范围不符",
        )?;
        let dst = self.span(copy.destination_buffer_obj_id, 0, LIMIT)?;
        require(dst.base == OUTPUT, "纹理回读缓冲区错误")?;
        Ok((src, dst, end))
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

    fn clear<'a>(&self, ops: &'a [u8], slot: usize) -> Result<&'a [u8]> {
        let tex = self.texture.ok_or_else(|| Error::other("没有颜色附件"))?;
        require(self.initialized, "渲染通道缺少已初始化纹理")?;
        let pass = op(ops, ops::RGFX_OP_ENCODER_BEGIN_RENDER, 248)?;
        let (desc, pass) = ops::RgfxRenderPassDesc::read_from_prefix(pass)
            .map_err(|_| Error::other("渲染通道截断"))?;
        let (color, mut tail) = ops::RgfxRenderPassColorAttachment::read_from_prefix(pass)
            .map_err(|_| Error::other("颜色附件截断"))?;
        require(
            desc == ops::RgfxRenderPassDesc {
                color_count: 1,
                flags: ops::RGFX_PASS_FLAG_RT_SIZE
                    | ops::RGFX_PASS_FLAG_RT_ARRAY_LENGTH
                    | ops::RGFX_PASS_FLAG_DEFAULT_RASTER_SAMPLE_COUNT,
                render_target_array_length: 1,
                render_target_width: 128,
                render_target_height: 128,
                default_raster_sample_count: 1,
                ..Default::default()
            },
            "渲染目标大小或标志不符",
        )?;
        require(
            color
                .clear_color_bits
                .into_iter()
                .all(|bits| (0.0..=1.0).contains(&f64::from_bits(bits)))
                && color
                    == ops::RgfxRenderPassColorAttachment {
                        texture_obj_id: tex,
                        clear_color_bits: color.clear_color_bits,
                        load_action: 2,
                        store_action: 1,
                        ..Default::default()
                    },
            "颜色附件、清除值或保留动作错误",
        )?;
        for tag in [
            ops::render::RGFX_OP_RENDER_WAIT_FOR_FENCE,
            ops::render::RGFX_OP_RENDER_UPDATE_FENCE,
        ] {
            let data = op(tail, tag, 24)?;
            require(
                data.get(..8) == Some(self.fences[slot].to_le_bytes().as_slice())
                    && data.get(8..16) == Some(3u64.to_le_bytes().as_slice()),
                "渲染栅栏编号或阶段错误",
            )?;
            tail = &data[16..];
        }
        op(tail, ops::RGFX_OP_ENCODER_END, 8)
    }

    pub fn blit(&mut self, seq: u64, cmd: &[u8]) -> Result<(u64, Option<Span>, Span)> {
        let (head, ops) = ops::RgfxCommandBuffer::read_from_prefix(cmd)
            .map_err(|_| Error::other("命令缓冲截断"))?;
        require(
            (1..=1024).contains(&seq)
                && head.header.r#type == RGFX_CMD_COMMAND_BUFFER
                && head.header.seqno == seq
                && head.header.size as usize == cmd.len()
                && head.queue_obj_id == QUEUE
                && head.op_bytes == ops.len() as u64,
            "Metal 命令头错误",
        )?;
        self.unique(head.cb_obj_id)?;
        require(self.fences.len() == 8, "队列栅栏未就绪")?;
        // 队列按编码器而非命令缓冲轮转八个栅栏。清屏和后续读回分别消耗一槽。
        let index = seq - 1 + self.clears;
        let render = ops.starts_with(&ops::RGFX_OP_ENCODER_BEGIN_RENDER.to_le_bytes());
        let ops = if render {
            require(index >= 8, "当前仅接受带有前序栅栏的渲染通道")?;
            self.clear(ops, (index % 8) as usize)?
        } else {
            ops
        };
        let index = index + u64::from(render);
        let fence = self.fences[(index % 8) as usize];
        let mut body = op(ops, ops::RGFX_OP_ENCODER_BEGIN_BLIT, 8)?;
        if index >= 8 {
            body = barrier(body, RGFX_OP_BLIT_WAIT_FOR_FENCE, fence)?;
        }
        require(!render || body.len() == 136, "清屏后必须完整读回纹理")?;
        let (src, dst, end) = match body.len() {
            136 | 248 => self.texture_pass(body)?,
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
        self.clears += u64::from(render);
        if body.len() == 248 {
            self.initialized = true;
        }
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

    fn append(v: &mut Vec<u8>, tag: u16, data: &[u8]) {
        v.extend_from_slice(
            ops::RgfxOpHeader {
                tag,
                flags: 0,
                len: 8 + data.len() as u32,
            }
            .as_bytes(),
        );
        v.extend_from_slice(data);
    }

    fn texture_table() -> Result<Table> {
        let mut t = Table {
            fences: (1..=8).map(|i| QUEUE + i).collect(),
            last: QUEUE + 8,
            ..Default::default()
        };
        for (id, offset) in [(QUEUE + 9, INPUT), (QUEUE + 10, OUTPUT)] {
            let b = RgfxBufferOverHostMemory {
                header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
                obj_id: id,
                length: LIMIT,
                region_offset: offset,
                ..Default::default()
            };
            t.create(b.as_bytes())?;
        }
        let texture = RgfxTextureCreate {
            header: header::<RgfxTextureCreate>(RGFX_CMD_TEXTURE_CREATE, 0),
            obj_id: QUEUE + 11,
            resource_id: 1,
            gpu_address: RGFX_CONTEXT_VA_BASE + 2 * RGFX_CONTEXT_VA_SPAN + 2 * LIMIT,
            desc: RgfxTextureDescriptor {
                pixel_format: 80,
                texture_type: 2,
                width: 128,
                height: 128,
                depth: 1,
                mipmap_level_count: 1,
                array_length: 1,
                sample_count: 1,
                usage: 5,
                options: 32,
                swizzle: 0x05040302,
                ..Default::default()
            },
            ..Default::default()
        };
        for at in [0, 4, 24, 32, 40, 56, 60, 64, 68, 88, 92] {
            let mut bad = texture.as_bytes().to_vec();
            bad[at] ^= 1;
            assert!(t.create_texture(&bad).is_err());
        }
        t.create_texture(texture.as_bytes())?;
        Ok(t)
    }

    fn transfers(rect: [u64; 4]) -> Vec<u8> {
        let [x, y, w, h] = rect;
        let mut buf = Vec::new();
        if w != 0 {
            let pitch = (4 * w).next_multiple_of(256);
            let copy = RgfxBlitOpCopyBufferToTexture {
                source_buffer_obj_id: QUEUE + 9,
                destination_texture_obj_id: QUEUE + 11,
                source_bytes_per_row: pitch,
                source_bytes_per_image: pitch * h,
                source_size_width: w,
                source_size_height: h,
                source_size_depth: 1,
                destination_origin_x: x,
                destination_origin_y: y,
                ..Default::default()
            };
            append(
                &mut buf,
                RGFX_OP_BLIT_COPY_BUFFER_TO_TEXTURE,
                copy.as_bytes(),
            );
        }
        let read = RgfxBlitOpCopyTextureToBuffer {
            source_texture_obj_id: QUEUE + 11,
            destination_buffer_obj_id: QUEUE + 10,
            source_size_width: 128,
            source_size_height: 128,
            source_size_depth: 1,
            destination_bytes_per_row: 512,
            destination_bytes_per_image: LIMIT,
            ..Default::default()
        };
        append(
            &mut buf,
            RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER,
            read.as_bytes(),
        );
        append(
            &mut buf,
            RGFX_OP_BLIT_UPDATE_FENCE,
            &(QUEUE + 1).to_le_bytes(),
        );
        append(&mut buf, ops::RGFX_OP_ENCODER_END, &[]);
        buf
    }

    #[test]
    fn texture_requires_full_init_and_valid_ranges() -> Result<()> {
        let mut t = texture_table()?;
        let corner = transfers([127, 127, 1, 1]);
        let read = transfers([0; 4]);
        assert!(t.texture_pass(&corner).is_err());
        assert!(t.texture_pass(&read).is_err());
        let full = transfers([0, 0, 128, 128]);
        assert_eq!(t.texture_pass(&full)?.0.unwrap().len, 65536);
        t.initialized = true;
        assert_eq!(t.texture_pass(&corner)?.0.unwrap().len, 256);
        assert!(t.texture_pass(&read)?.0.is_none());
        for rect in [
            [127, 127, 2, 1],
            [0, u64::MAX, 1, 2],
            [0, 0, 1, 129],
            [0, 0, 128, 0],
        ] {
            assert!(t.texture_pass(&transfers(rect)).is_err());
        }
        for at in [
            0, 4, 8, 16, 24, 32, 40, 64, 72, 80, 104, 112, 120, 128, 136, 208,
        ] {
            let mut bad = corner.clone();
            bad[at] ^= 1;
            assert!(t.texture_pass(&bad).is_err(), "字段 {at}");
        }
        assert!(!t.release(QUEUE + 11)?);
        assert!(t.texture_pass(&full).is_err());
        Ok(())
    }

    #[test]
    fn render_clear_checks_attachments_and_both_fences() -> Result<()> {
        let mut t = texture_table()?;
        t.initialized = true;
        let desc = ops::RgfxRenderPassDesc {
            color_count: 1,
            flags: 7,
            render_target_array_length: 1,
            render_target_width: 128,
            render_target_height: 128,
            default_raster_sample_count: 1,
            ..Default::default()
        };
        let color = ops::RgfxRenderPassColorAttachment {
            texture_obj_id: QUEUE + 11,
            load_action: 2,
            store_action: 1,
            clear_color_bits: [0, 0, 0, 1f64.to_bits()],
            ..Default::default()
        };
        let mut pass = Vec::new();
        append(
            &mut pass,
            ops::RGFX_OP_ENCODER_BEGIN_RENDER,
            &[desc.as_bytes(), color.as_bytes()].concat(),
        );
        for tag in [
            ops::render::RGFX_OP_RENDER_WAIT_FOR_FENCE,
            ops::render::RGFX_OP_RENDER_UPDATE_FENCE,
        ] {
            append(&mut pass, tag, [QUEUE + 1, 3].as_bytes());
        }
        append(&mut pass, ops::RGFX_OP_ENCODER_END, &[]);
        assert!(t.clear(&pass, 0)?.is_empty());
        assert!(t.clear(&pass, 1).is_err());
        for at in [
            0, 8, 12, 20, 160, 168, 208, 212, 248, 256, 264, 272, 280, 288, 296,
        ] {
            let mut bad = pass.clone();
            bad[at] ^= 1;
            assert!(t.clear(&bad, 0).is_err(), "字段 {at}");
        }
        pass[176..184].copy_from_slice(&f64::NAN.to_le_bytes());
        assert!(t.clear(&pass, 0).is_err());
        Ok(())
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
