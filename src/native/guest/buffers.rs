use super::*;
use std::collections::BTreeSet;
mod arguments;
mod batch;
pub(super) mod display;
mod library;

const SLOTS: usize = 8;
const SURFACES: usize = 4;
const START: u64 = RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0x100000;
const LARGE_START: u64 = START + SLOTS as u64 * SIZE as u64;
// 四个图层之后的 64 KiB 由布局查询独占。
const BULK_START: u64 = LARGE_START + SURFACES as u64 * metal_wire::SURFACE_BYTES + SIZE as u64;

fn slot_start(index: usize) -> u64 {
    if index < SLOTS {
        START + index as u64 * SIZE as u64
    } else if index < SLOTS + SURFACES {
        LARGE_START + (index - SLOTS) as u64 * metal_wire::SURFACE_BYTES
    } else {
        BULK_START + (index - SLOTS - SURFACES) as u64 * metal_wire::BULK_BYTES
    }
}

#[derive(Default)]
struct Pool {
    slots: [Option<(u64, u64)>; SLOTS + SURFACES + SLOTS],
    granted: usize,
    surface_grants: [bool; SURFACES],
    bulk_grants: [bool; SLOTS],
    serial: u64,
}

impl Pool {
    fn allocate(&mut self, len: u64) -> Result<(u64, u64, bool)> {
        self.allocate_named(len, None)
    }
    fn allocate_named(&mut self, len: u64, object: Option<u64>) -> Result<(u64, u64, bool)> {
        if len == 0 || len > SIZE as u64 {
            return Err("缓冲区长度无效".into());
        }
        let lane = self.slots[..SLOTS]
            .iter()
            .position(Option::is_none)
            .ok_or("本连接的缓冲区已用完")?;
        self.serial += 1;
        let id = object.unwrap_or(QUEUE + 0x10000 + self.serial);
        self.slots[lane] = Some((id, len));
        let fresh = lane >= self.granted;
        self.granted = self.granted.max(lane + 1);
        Ok((id, slot_start(lane), fresh))
    }
    fn allocate_surface(&mut self, slot: usize, id: u64, len: u64) -> Result<(u64, u64, bool)> {
        if slot >= SURFACES
            || len <= SIZE as u64
            || len > metal_wire::SURFACE_BYTES
            || self.slots[SLOTS + slot].is_some()
        {
            return Err("回读槽位或尺寸无效".into());
        }
        self.slots[SLOTS + slot] = Some((id, len));
        self.serial += 1;
        let fresh = !std::mem::replace(&mut self.surface_grants[slot], true);
        Ok((id, slot_start(SLOTS + slot), fresh))
    }
    fn position(&self, id: u64) -> Result<usize> {
        self.slots
            .iter()
            .position(|s| s.is_some_and(|(handle, _)| handle == id))
            .ok_or_else(|| "未分配或已归还的缓冲区".into())
    }
    fn allocate_bulk(&mut self, slot: usize, id: u64, len: u64) -> Result<(u64, u64, bool)> {
        if slot >= SLOTS
            || !(SIZE as u64..=metal_wire::BULK_BYTES).contains(&len)
            || self.slots[SLOTS + SURFACES + slot].is_some()
        {
            return Err("大缓冲槽位或长度无效".into());
        }
        self.slots[SLOTS + SURFACES + slot] = Some((id, len));
        self.serial += 1;
        let fresh = !std::mem::replace(&mut self.bulk_grants[slot], true);
        Ok((id, slot_start(SLOTS + SURFACES + slot), fresh))
    }
    fn release(&mut self, id: u64) -> Result<()> {
        let lane = self.position(id)?;
        self.slots[lane] = None;
        Ok(())
    }
    fn range(&self, id: u64, pos: u64, n: u64) -> Result<usize> {
        let i = self.position(id)?;
        let (_, len) = self.slots[i].ok_or("未分配的缓冲区")?;
        if n == 0 || pos.checked_add(n).is_none_or(|end| end > len) {
            return Err("请求超过缓冲区范围".into());
        }
        Ok(slot_start(i) as usize + pos as usize)
    }
    fn layer_range(&self, live: bool, id: u64, pos: u32, n: usize) -> Result<usize> {
        let i = self.position(id)?;
        if !live || i < SLOTS || pos != 0 || self.slots[i] != Some((id, n as u64)) {
            return Err("分块读回只接受完整的活动图层缓冲".into());
        }
        Ok(slot_start(i) as usize)
    }
}

fn read_blocks(n: usize) -> impl Iterator<Item = (usize, usize)> {
    (0..n)
        .step_by(READ_CHUNK)
        .map(move |start| (start, (n - start).min(READ_CHUNK)))
}

fn header(data: &[u8], tag: u16, n: u32) -> Result<&[u8]> {
    let (op, tail) = ops::RgfxOpHeader::read_from_prefix(data).map_err(|_| "操作头不完整")?;
    if op.flags != 0 || op.tag != tag || op.len != n {
        return Err("操作头不符".into());
    }
    Ok(tail)
}

fn validate_blit(pool: &Pool, seq: u64, data: &[u8]) -> Result<()> {
    let (cmd, ops) =
        ops::RgfxCommandBuffer::read_from_prefix(data).map_err(|_| "缺少命令缓冲头")?;
    if cmd.header.r#type != RGFX_CMD_COMMAND_BUFFER
        || cmd.header.size as usize != data.len()
        || cmd.header.seqno != seq
        || cmd.queue_obj_id != QUEUE
        || cmd.cb_obj_id != 200 + seq
        || cmd.op_bytes != ops.len() as u64
    {
        return Err("命令序号、类型或对象不符".into());
    }
    let ops = header(ops, ops::RGFX_OP_ENCODER_BEGIN_BLIT, 8)?;
    let tail = match data.len() {
        104 => {
            let body = header(ops, RGFX_OP_BLIT_FILL_BUFFER, 40)?;
            let (fill, tail) =
                RgfxBlitOpFillBuffer::read_from_prefix(body).map_err(|_| "填充参数不完整")?;
            if fill.reserved_19 != [0; 7] || (fill.range_location | fill.range_length) & 3 != 0 {
                return Err("填充对齐或保留字段错误".into());
            }
            pool.range(fill.buffer_obj_id, fill.range_location, fill.range_length)?;
            tail
        }
        112 => {
            let body = header(ops, RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER, 48)?;
            let (copy, tail) = RgfxBlitOpCopyBufferToBuffer::read_from_prefix(body)
                .map_err(|_| "复制参数不完整")?;
            if copy.source_buffer_obj_id == copy.destination_buffer_obj_id
                || (copy.source_offset | copy.destination_offset | copy.size) & 3 != 0
            {
                return Err("复制要求两个独立对象和四字节对齐区间".into());
            }
            pool.range(copy.source_buffer_obj_id, copy.source_offset, copy.size)?;
            pool.range(
                copy.destination_buffer_obj_id,
                copy.destination_offset,
                copy.size,
            )?;
            tail
        }
        _ => return Err("不支持的缓冲区操作".into()),
    };
    let tail = header(tail, ops::RGFX_OP_ENCODER_END, 8)?;
    if !header(tail, ops::RGFX_OP_SUBMITTED, 8)?.is_empty() {
        return Err("操作流尾部多余".into());
    }
    Ok(())
}

impl Native {
    pub fn set_trace_slot(&mut self, slot: u32) {
        self.trace_slot = Some(slot);
    }

    fn trace(&self, message: std::fmt::Arguments<'_>) {
        if let Some(slot) = self.trace_slot {
            eprintln!("MUX_TRACE slot={slot} {message}");
        } else {
            eprintln!("{message}");
        }
    }

    fn write_device_info(&self, out: &mut impl Write) -> Result<()> {
        // 设备创建时写入的只读能力页，位于完成环末端和第一个分配区之间。
        const _: () = assert!(
            RGFX_DEVICE_INFO_OFFSET + size_of::<RgfxDeviceInfo>() as u64 <= RGFX_ALLOCATIONS_OFFSET
        );
        let reg = |at: u32| unsafe { (self.read)(self.device, at.into()) };
        let version = reg(RGFX_REG_VERSION);
        let features =
            u64::from(reg(RGFX_REG_FEATURES_LO)) | u64::from(reg(RGFX_REG_FEATURES_HI)) << 32;
        let info = unsafe {
            self.base
                .add(RGFX_DEVICE_INFO_OFFSET as usize)
                .cast::<RgfxDeviceInfo>()
                .read_unaligned()
        };
        if version != RGFX_VERSION
            || info.version != RGFX_DEVICE_INFO_VERSION
            || info.name_len == 0
            || info.name_len as usize > RGFX_DEVICE_NAME_LEN
            || info.architecture_name_len as usize > RGFX_DEVICE_ARCHITECTURE_NAME_LEN
            || info.family_count as usize > RGFX_DEVICE_INFO_FAMILIES
            || info.feature_set_count as usize > RGFX_DEVICE_INFO_FEATURE_SETS
            || info.format_count as usize > RGFX_DEVICE_INFO_FORMATS
        {
            return Err(format!(
                "设备信息无效 wire={version} info={} name={} formats={}",
                info.version, info.name_len, info.format_count
            )
            .into());
        }
        self.trace(format_args!(
            "RGFX07_DEVICE version={version} info={} name_bytes={} formats={} families={} features={features}",
            info.version, info.name_len, info.format_count, info.family_count
        ));
        out.write_all(&RGFX_MAGIC.to_le_bytes())?;
        out.write_all(&version.to_le_bytes())?;
        out.write_all(&features.to_le_bytes())?;
        out.write_all(info.as_bytes())?;
        Ok(())
    }

    fn register_buffer(&mut self, id: u64, offset: u64, length: u64, fresh: bool) -> Result<()> {
        let capacity = if offset >= BULK_START {
            metal_wire::BULK_BYTES
        } else if offset >= LARGE_START {
            metal_wire::SURFACE_BYTES
        } else {
            SIZE as u64
        };
        if length > capacity
            || offset
                .checked_add(capacity)
                .is_none_or(|end| end > self.region_bytes)
        {
            return Err("缓冲槽超出设备内存".into());
        }
        if fresh {
            let grant = RgfxBlockGrant {
                context: 2,
                offset,
                size: capacity,
                ..Default::default()
            };
            self.control_post(RGFX_CMD_BLOCK_GRANT, &grant.as_bytes()[16..])?;
        }
        // 已核对整槽范围。每次只向设备注册并清零本次使用的区间。
        unsafe {
            ptr::write_bytes(self.base.add(offset as usize), 0, length as usize);
        }
        let b = RgfxBufferOverHostMemory {
            obj_id: id,
            region_offset: offset,
            length,
            ..Default::default()
        };
        self.control_post(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, &b.as_bytes()[16..])
    }

    fn submit_blit(
        &self,
        ring: &mut Ring,
        data: &[u8],
        out: &mut impl Write,
        native_id: Option<u64>,
    ) -> Result<()> {
        self.post(ring, RGFX_CMD_COMMAND_BUFFER, &data[16..])?;
        let mut submitted = false;
        loop {
            let message = self.receive(ring)?;
            let (h, _) = RgfxMsgHeader::read_from_prefix(&message).map_err(|_| "缺少事件头")?;
            match h.r#type {
                RGFX_EVT_CB_SUBMITTED if !submitted && native_id.is_none() => {
                    let ack =
                        RgfxCbSubmitted::read_from_bytes(&message).map_err(|_| "提交事件错误")?;
                    if ack.cb_obj_id != 200 + ring.seq {
                        return Err("提交对象不符".into());
                    }
                    submitted = true;
                }
                RGFX_EVT_CB_SCHEDULED => continue,
                RGFX_EVT_CB_COMPLETE if submitted || native_id.is_some() => {
                    let done =
                        RgfxCbComplete::read_from_bytes(&message).map_err(|_| "完成事件错误")?;
                    if done.cb_obj_id != native_id.unwrap_or(200 + ring.seq)
                        || done.status != RGFX_CB_OK
                        || done.error_code != 0
                        || done.gpu_end_ns < done.gpu_start_ns
                    {
                        return Err("缓冲操作执行失败".into());
                    }
                    out.write_all(&message)?;
                    return Ok(());
                }
                _ => return Err("事件顺序错误".into()),
            }
            out.write_all(&message)?;
            out.flush()?;
        }
    }

    pub(super) fn serve_buffers(
        &mut self,
        input: &mut impl Read,
        out: &mut impl Write,
        seed: u8,
        metal: bool,
        live: bool,
    ) -> Result<()> {
        let mut pool = Pool::default();
        let mut display = display::Display::default();
        let mut pending_layer = None;
        let mut objects = metal_wire::Table::default();
        objects.live = live;
        let mut refused_pipelines = BTreeSet::new();
        let max_requests = if live { u32::MAX - 2 } else { 8192 };
        let mut fences = 0;
        let mut textures = 0;
        let mut depth_states = 0;
        let mut depth_textures = 0;
        let mut bulk_count = 0u64;
        let mut bulk_uploads = 0u64;
        let mut bulk_bytes = 0u64;
        let mut libraries = 0;
        let mut pipelines = 0;
        let mut queried = false;
        let mut gpu_ns = 0;
        let mut grouped = batch::Totals::default();
        let mut arguments = arguments::Arguments::default();
        let mut library = library::Stream::default();
        let mut ring = self.setup_queue_at(0, QUEUE, !metal)?;
        let mut second: Option<(u64, Ring)> = None;
        let mut second_gpu = 0;
        out.write_all(&[seed])?;
        out.flush()?;
        let mut uploaded = 0usize;
        let mut downloaded = 0usize;
        for _ in 0..max_requests {
            let mut head = [0; 8];
            if let Err(error) = input.read_exact(&mut head) {
                if live && queried && error.kind() == std::io::ErrorKind::ConnectionAborted {
                    // 持久应用在停服时可以没有结束包。这里只报告已完成的命令，是否有序回收另由队列回执确认。
                    let completed = ring.seq + second.as_ref().map_or(0, |(_, q)| q.seq);
                    self.trace(format_args!(
                        "METAL_DISCONNECTED completed={completed} empty={} empty_blits={} clears={} draws={} layers={} pipelines={pipelines} libraries={libraries} gpu_ns={}",
                        objects.empty_commands,objects.empty_blits,objects.clears,objects.draws,objects.composition_draws,gpu_ns+grouped.gpu_ns));
                }
                return Err(error.into());
            }
            let op = u32::from_le_bytes(head[..4].try_into()?);
            let len = u32::from_le_bytes(head[4..].try_into()?) as usize;
            if len > SIZE + 12 {
                return Err("请求长度超限".into());
            }
            let mut data = vec![0; len];
            input.read_exact(&mut data)?;
            if library.pending() && op != 11 {
                return Err("未传完着色器库时出现其他命令".into());
            }
            let last_layer = pending_layer.take();
            match (op, len) {
                (12, 80 | 112..=16464) if live && queried && metal => {
                    let source = last_layer.ok_or("显示输出没有相邻的纹理回读")?;
                    let pixels = display.render(self, &pool, source, &data)?;
                    for (at, n) in read_blocks(pixels.len()) {
                        out.write_all(&pixels[at..at + n])?;
                        if at + n < pixels.len() {
                            out.flush()?;
                        }
                    }
                    downloaded += pixels.len();
                }
                (10, 80..=4096)
                    if metal
                        && live
                        && queried
                        && data.starts_with(&RGFX_CMD_ARGUMENT_LAYOUT.to_le_bytes()) =>
                {
                    objects.create(&data)?;
                    arguments.query(self, &data, out)?;
                }
                (8, 1..=65536) if metal && queried && second.is_none() => {
                    let jobs = batch::plan(&data, &pool, &mut objects, ring.seq)?;
                    let reply = self.submit_group(&mut ring, &jobs, &mut grouped)?;
                    out.write_all(&reply)?;
                }
                (7, 0) if metal && !queried && ring.seq == 0 && objects.empty() => {
                    self.write_device_info(out)?;
                    queried = true;
                }
                (1, 4) if !metal => {
                    let size = u32::from_le_bytes(data[..4].try_into()?);
                    let (id, offset, fresh) = pool.allocate(u64::from(size))?;
                    self.register_buffer(id, offset, u64::from(size), fresh)?;
                    out.write_all(&id.to_le_bytes())?;
                }
                (1, 152..=16384) | (11, 16..=65544)
                    if metal
                        && ((op == 11 && live && queried)
                            || (op == 1
                                && (live || len == metal_wire::LIBRARY_BYTES)
                                && data.starts_with(&RGFX_CMD_LIBRARY_CREATE.to_le_bytes()))) =>
                {
                    if op == 11 {
                        let Some(whole) = library.accept(&data)? else {
                            out.write_all(&[11])?;
                            out.flush()?;
                            continue;
                        };
                        data = whole;
                    }
                    let id = objects.create_library(&data)?;
                    let reply = if op == 11 {
                        library.create(self, &data)?
                    } else {
                        self.call(RGFX_CMD_LIBRARY_CREATE, &data[16..])?
                    };
                    let done =
                        RgfxComplete::read_from_bytes(&reply).map_err(|_| "Metal 库回复无效")?;
                    if done.header.r#type != RGFX_EVT_COMPLETE {
                        return Err(format!("加载客体 Metal 库失败 {done:?}").into());
                    }
                    match done.status {
                        RGFX_STATUS_OK => {
                            arguments.library(id);
                            libraries += 1;
                            out.write_all(&[1])?;
                        }
                        RGFX_STATUS_REFUSED if live => {
                            objects.release(id)?;
                            self.trace(format_args!(
                                "LIBRARY_REFUSED object={id} seq={}",
                                done.header.seqno
                            ));
                            out.write_all(&[RGFX_STATUS_REFUSED as u8])?;
                        }
                        _ => return Err(format!("加载客体 Metal 库失败 {done:?}").into()),
                    }
                }
                (1, 496..=16384)
                    if metal
                        && (live || len == metal_wire::PIPELINE_BYTES)
                        && data.starts_with(&RGFX_CMD_RENDER_PIPELINE_CREATE.to_le_bytes()) =>
                {
                    let (desc, _) = RgfxRenderPipelineCreate::read_from_prefix(&data)
                        .map_err(|_| "管线描述不完整")?;
                    if desc.vertex_layout_count > 0
                        || desc.vertex_constant_count > 0
                        || desc.fragment_constant_count > 0
                        || desc.colors[0].blending_enabled != 0
                    {
                        self.trace(format_args!("METAL_PIPELINE_STATE object={} bytes={} layouts={} attributes={} vertex_constants={} fragment_constants={} blend={} flags={} label={}",desc.obj_id,len,desc.vertex_layout_count,desc.vertex_attribute_count,desc.vertex_constant_count,desc.fragment_constant_count,desc.colors[0].blending_enabled,desc.flags,desc.label_len));
                    }
                    let id = objects.create_pipeline(&data)?;
                    let reply = self.call(RGFX_CMD_RENDER_PIPELINE_CREATE, &data[16..])?;
                    let info = RgfxPipelineReflection::read_from_bytes(&reply)
                        .map_err(|_| "管线反射长度不符")?;
                    if info.header.r#type != RGFX_EVT_PIPELINE_REFLECTION
                        || info.obj_id != id
                        || info.kind != RGFX_PIPELINE_KIND_RENDER
                        || !(info.status == RGFX_PIPELINE_OK
                            || (live
                                && info.status == RGFX_PIPELINE_REFUSED
                                && info.gpu_resource_id == 0))
                    {
                        return Err(format!("客体绘制管线创建失败 {info:?}").into());
                    }
                    if info.status == RGFX_PIPELINE_REFUSED {
                        // Reims 保留拒绝记录直到收到销毁消息。立即禁止该编号参与绘制，允许应用重新创建管线。
                        objects.release(id)?;
                        refused_pipelines.insert(id);
                        self.trace(format_args!(
                            "PIPELINE_REFUSED object={id} seq={}",
                            info.header.seqno
                        ));
                    } else {
                        pipelines += 1;
                        if live {
                            let (desc, _) = RgfxRenderPipelineCreate::read_from_prefix(&data)
                                .map_err(|_| "管线库引用不完整")?;
                            if desc.depth_pixel_format != 0 {
                                self.trace(format_args!(
                                    "DEPTH_PIPELINE object={id} format={}",
                                    desc.depth_pixel_format
                                ));
                            }
                            arguments.pipeline(&desc, &data);
                            self.trace(format_args!(
                                "PIPELINE_SOURCES object={id} vertex={} fragment={} format={}",
                                desc.vertex_library_obj_id,
                                desc.fragment_library_obj_id,
                                desc.colors[0].pixel_format
                            ));
                        }
                        self.trace(format_args!(
                            "RGFX07_PIPELINE object={id} resource={} threads={} seq={}",
                            info.gpu_resource_id,
                            info.max_total_threads_per_threadgroup,
                            info.header.seqno,
                        ));
                    }
                    out.write_all(&[1])?;
                    out.write_all(&reply)?;
                }
                (1, 80)
                    if live
                        && metal
                        && queried
                        && data.starts_with(&RGFX_CMD_SAMPLER_CREATE.to_le_bytes()) =>
                {
                    let (s, _) = RgfxSamplerCreate::read_from_prefix(&data)
                        .map_err(|_| "采样器描述不完整")?;
                    objects.create(&data)?;
                    let reply = self.call(RGFX_CMD_SAMPLER_CREATE, &data[16..])?;
                    let answer =
                        RgfxSamplerState::read_from_bytes(&reply).map_err(|_| "采样器回执截断")?;
                    if answer.header.r#type != RGFX_EVT_SAMPLER_STATE
                        || answer.header.size as usize != reply.len()
                        || answer.reserved_14 != 0
                        || !matches!(answer.status, RGFX_STATUS_OK | RGFX_STATUS_REFUSED)
                    {
                        return Err("采样器状态错误".into());
                    }
                    if answer.status != RGFX_STATUS_OK {
                        objects.release(s.obj_id)?;
                    }
                    self.trace(format_args!(
                        "METAL_SAMPLER object={} status={} min={} mag={} mip={} resource={}",
                        s.obj_id,
                        answer.status,
                        s.min_filter,
                        s.mag_filter,
                        s.mip_filter,
                        answer.gpu_resource_id
                    ));
                    out.write_all(&reply)?;
                }
                (1, 80)
                    if live
                        && metal
                        && queried
                        && data.starts_with(&RGFX_CMD_DEPTH_STENCIL_CREATE.to_le_bytes()) =>
                {
                    objects.create(&data)?;
                    let state = RgfxDepthStencilCreate::read_from_bytes(&data)
                        .map_err(|_| "深度状态不完整")?;
                    self.control_post(RGFX_CMD_DEPTH_STENCIL_CREATE, &data[16..])?;
                    depth_states += 1;
                    self.trace(format_args!(
                        "DEPTH_STATE object={} compare={} write={}",
                        state.obj_id, state.depth_compare, state.depth_write_enabled
                    ));
                    out.write_all(&[1])?;
                }
                (1, 104 | 160) if metal && (len == 104 || live) => {
                    let view = live
                        && len == 104
                        && data.starts_with(&RGFX_CMD_TEXTURE_FROM_BUFFER.to_le_bytes());
                    if view {
                        let t = RgfxTextureFromBuffer::read_from_bytes(&data)
                            .map_err(|_| "线性纹理描述截断")?;
                        self.trace(format_args!("METAL_VIEW_REQUEST object={} buffer={} format={} type={} width={} height={} pitch={} offset={} options={} usage={}",
                            t.obj_id,t.buffer_obj_id,t.desc.pixel_format,t.desc.texture_type,t.desc.width,t.desc.height,t.bytes_per_row,t.offset,t.desc.options,t.desc.usage));
                    }
                    objects.create_texture(&data)?;
                    let kind = if view {
                        RGFX_CMD_TEXTURE_FROM_BUFFER
                    } else if len == 104 {
                        RGFX_CMD_TEXTURE_CREATE
                    } else {
                        RGFX_CMD_TEXTURE_FROM_IOSURFACE
                    };
                    if textures == 0 {
                        let claim = RgfxResourceIdChunk {
                            context: 2,
                            chunk: 0,
                            ..Default::default()
                        };
                        self.control_post(RGFX_CMD_RESOURCE_ID_CHUNK, &claim.as_bytes()[16..])?;
                    }
                    if view {
                        let mut t = RgfxTextureFromBuffer::read_from_bytes(&data)
                            .map_err(|_| "线性纹理描述截断")?;
                        // 托管写入已由客体逐区间同步，宿主注册的同一份存储为 Shared。
                        t.desc.options = 0;
                        self.control_post(kind, &t.as_bytes()[16..])?;
                        self.trace(format_args!(
                            "METAL_VIEW object={} resource={} buffer={}",
                            t.obj_id, t.resource_id, t.buffer_obj_id
                        ));
                    } else {
                        self.control_post(kind, &data[16..])?;
                    }
                    if kind == RGFX_CMD_TEXTURE_FROM_IOSURFACE {
                        let (m, _) = RgfxTextureFromIOSurface::read_from_prefix(&data)
                            .map_err(|_| "表面属性截断")?;
                        let role = if m.desc.usage == 4 { "TARGET" } else { "INPUT" };
                        self.trace(format_args!(
                            "SURFACE_{role} texture={} buffer={} surface={} width={} height={} pitch={}",
                            m.obj_id,m.buffer_obj_id,m.iosurface_id,m.desc.width,m.desc.height,m.bytes_per_row));
                    } else if !view {
                        let texture = RgfxTextureCreate::read_from_bytes(&data)
                            .map_err(|_| "纹理创建消息不完整")?;
                        if matches!(texture.desc.pixel_format, 250 | 252) {
                            depth_textures += 1;
                            self.trace(format_args!(
                                "DEPTH_TEXTURE object={} format={} width={} height={} usage={}",
                                texture.obj_id,
                                texture.desc.pixel_format,
                                texture.desc.width,
                                texture.desc.height,
                                texture.desc.usage
                            ));
                        }
                    }
                    textures += 1;
                    out.write_all(&[1])?;
                }
                (1, 56)
                    if live
                        && metal
                        && queried
                        && data.starts_with(&RGFX_CMD_QUEUE_CREATE.to_le_bytes()) =>
                {
                    objects.create(&data)?;
                    let q =
                        RgfxQueueCreate::read_from_bytes(&data).map_err(|_| "队列消息不完整")?;
                    let next = self.setup_queue_at(1, q.obj_id, false)?;
                    self.trace(format_args!(
                        "METAL_SECOND_OPEN queue={} primary_sq={} primary_cq={} sq={} cq={}",
                        q.obj_id, ring.sq, ring.cq, next.sq, next.cq
                    ));
                    second = Some((q.obj_id, next));
                    out.write_all(&[1])?;
                }
                (1, 24 | 56) if metal => {
                    if data.starts_with(&RGFX_CMD_QUEUE_CREATE.to_le_bytes()) {
                        return Err("队列连接尚未就绪".into());
                    }
                    if let Some(b) = objects.create(&data)? {
                        let (id, offset, fresh) = if let Some(slot) =
                            metal_wire::surface_slot(b.region_offset, b.length)
                        {
                            pool.allocate_surface(slot, b.obj_id, b.length)?
                        } else if let Some(slot) = metal_wire::bulk_slot(b.region_offset, b.length)
                        {
                            bulk_count += 1;
                            self.trace(format_args!(
                                "METAL_BULK_BUFFER object={} slot={slot} bytes={} options={}",
                                b.obj_id, b.length, b.options
                            ));
                            pool.allocate_bulk(slot, b.obj_id, b.length)?
                        } else {
                            pool.allocate_named(b.length, Some(b.obj_id))?
                        };
                        self.register_buffer(id, offset, b.length, fresh)?;
                    } else {
                        self.control_post(RGFX_CMD_FENCE_CREATE, &data[16..])?;
                        fences += 1;
                    }
                    out.write_all(&[1])?;
                }
                (2, 8) => {
                    let id = u64::from_le_bytes(data[..8].try_into()?);
                    arguments.release(id);
                    if !metal || (!refused_pipelines.remove(&id) && objects.release(id)?) {
                        pool.release(id)?;
                    }
                    let drop = RgfxObjectDestroy {
                        obj_id: id,
                        ..Default::default()
                    };
                    self.control_post(RGFX_CMD_OBJECT_DESTROY, &drop.as_bytes()[16..])?;
                    out.write_all(&[2])?;
                }
                (3, 13..) | (4, 16) | (9, 16) => {
                    let id = u64::from_le_bytes(data[..8].try_into()?);
                    let pos = u32::from_le_bytes(data[8..12].try_into()?);
                    let n = if op == 3 {
                        len - 12
                    } else {
                        u32::from_le_bytes(data[12..].try_into()?) as usize
                    };
                    let at = if op == 9 {
                        pool.layer_range(live, id, pos, n)?
                    } else {
                        let limit = if live && op == 4 { READ_CHUNK } else { SIZE };
                        if n > limit {
                            return Err("单次缓冲传输过大".into());
                        }
                        pool.range(id, u64::from(pos), n as u64)?
                    };
                    // 当前连接只在没有在途命令时读写设备共享区，地址由本地槽表解析。
                    if op == 3 {
                        objects.note_upload(id, u64::from(pos), n as u64)?;
                        if at >= BULK_START as usize {
                            bulk_uploads += 1;
                            bulk_bytes += n as u64;
                        }
                        unsafe {
                            ptr::copy_nonoverlapping(data[12..].as_ptr(), self.base.add(at), n)
                        }
                        uploaded += n;
                        out.write_all(&[3])?;
                    } else {
                        objects.note_readback(id, u64::from(pos), n as u64)?;
                        let mut readback = vec![0u8; n.min(READ_CHUNK)];
                        for (start, bytes) in read_blocks(n) {
                            unsafe {
                                ptr::copy_nonoverlapping(
                                    self.base.add(at + start),
                                    readback.as_mut_ptr(),
                                    bytes,
                                )
                            }
                            out.write_all(&readback[..bytes])?;
                            if start + bytes < n {
                                out.flush()?;
                            }
                        }
                        downloaded += n;
                    }
                }
                (5, 104 | 112) if !metal => {
                    validate_blit(&pool, ring.seq + 1, &data)?;
                    self.submit_blit(&mut ring, &data, out, None)?;
                }
                (5, 40 | 72 | 88 | 112..=16384)
                    if metal
                        && ((live && len.is_multiple_of(8))
                            || matches!(
                                len,
                                112 | 120
                                    | 128
                                    | 136
                                    | 184
                                    | 200
                                    | 296
                                    | 312
                                    | 320
                                    | 344
                                    | 464
                                    | 480
                                    | 504
                                    | 784
                                    | 808
                                    | 928
                                    | 944
                                    | 968
                            )) =>
                {
                    let seq = ring.seq + second.as_ref().map_or(0, |(_, q)| q.seq) + 1;
                    let previous = (objects.composition_draws, objects.blended_draws);
                    let packet = objects.decode(seq, &data)?;
                    for span in packet.src.iter().chain(packet.dst.iter()) {
                        let extent = u64::from(span.offset) + u64::from(span.len);
                        if !(metal_wire::window_range(span.base, extent)
                            || (live
                                && (metal_wire::surface_slot(span.base, extent).is_some()
                                    || metal_wire::bulk_range(span.base, extent).is_some())))
                        {
                            return Err("客体缓冲区位置无效".into());
                        }
                        pool.range(span.id, u64::from(span.offset), u64::from(span.len))?;
                    }
                    let mut message = Vec::new();
                    let (header, _) = ops::RgfxCommandBuffer::read_from_prefix(&data)
                        .map_err(|_| "命令头过短")?;
                    let target = if header.queue_obj_id == QUEUE {
                        &mut ring
                    } else {
                        &mut second
                            .as_mut()
                            .filter(|(qid, _)| *qid == header.queue_obj_id)
                            .ok_or("队列未创建")?
                            .1
                    };
                    arguments.submit(self, &pool, &packet, target, &data, &mut message)?;
                    let mut done = RgfxCbComplete::read_from_bytes(&message)
                        .map_err(|_| "Metal 完成消息错误")?;
                    if done.header.seqno != target.seq {
                        return Err("队列完成序号不符".into());
                    }
                    let elapsed = done.gpu_end_ns - done.gpu_start_ns;
                    if live
                        && let (Some(tex), Some(dst)) = (packet.texture, packet.dst.as_ref())
                        && dst.offset == 0
                        && dst.len > 65536
                        && let Ok((desc, true)) = objects.color_attachment(tex)
                        && desc.pixel_format == 80
                    {
                        pending_layer = Some(display::Source {
                            texture: tex,
                            buffer: dst.id,
                            bytes: dst.len,
                            width: desc.width,
                            height: desc.height,
                            seq,
                        });
                    }
                    if objects.composition_draws != previous.0 {
                        let texture = packet.texture.ok_or("合成提交缺少输出纹理")?;
                        self.trace(format_args!(
                            "METAL_LAYER_PASS seq={seq} queue={} target={texture} indexed={} blended={} gpu_ns={elapsed}",
                            header.queue_obj_id,objects.composition_draws-previous.0,objects.blended_draws-previous.1));
                    }
                    gpu_ns += elapsed;
                    if header.queue_obj_id != QUEUE {
                        second_gpu += elapsed;
                    }
                    // 设备按队列回执，客体共用的 Reims 完成环按原提交顺序分发。
                    done.header.seqno = seq;
                    out.write_all(done.as_bytes())?;
                }
                (6, 0)
                    if pool.slots.iter().all(Option::is_none)
                        && objects.empty()
                        && refused_pipelines.is_empty() =>
                {
                    if metal {
                        uploaded += grouped.upload;
                        downloaded += grouped.readback;
                        gpu_ns += grouped.gpu_ns;
                        let mut total = ring.seq;
                        arguments.report(self);
                        if objects.composition_draws > 0 {
                            self.trace(format_args!(
                                "METAL_COMPOSITION indexed={} blended={}",
                                objects.composition_draws, objects.blended_draws
                            ));
                        }
                        if bulk_count > 0 {
                            self.trace(format_args!("METAL_BULK buffers={bulk_count} uploads={bulk_uploads} bytes={bulk_bytes}"));
                        }
                        let depth = &objects.depth;
                        if depth_states != 0 || depth_textures != 0 {
                            self.trace(format_args!(
                                "METAL_DEPTH textures={depth_textures} states={depth_states} passes={} clears={} stores={} less={} writes={} back={} ccw={}",
                                depth.attachments,depth.clears,depth.stores,depth.less,depth.writes,depth.back,depth.counter_clockwise));
                        }
                        if objects.indexed_draws != 0 || objects.instanced_draws != 0 {
                            self.trace(format_args!(
                                "METAL_GEOMETRY indexed={} index_count={} index_bytes={} instanced={} instances={}",
                                objects.indexed_draws,objects.index_count,objects.index_bytes,objects.instanced_draws,objects.instances
                            ));
                        }
                        if objects.empty_commands != 0 || objects.empty_blits != 0 {
                            self.trace(format_args!(
                                "METAL_SYNC empty={} blit={}",
                                objects.empty_commands, objects.empty_blits
                            ));
                        }
                        if objects.strips > 0 {
                            self.trace(format_args!(
                                "METAL_STRIPS draws={} vertices={} first_sum={}",
                                objects.strips, objects.strip_vertices, objects.strip_starts
                            ));
                        }
                        if let Some((id, other)) = second {
                            total += other.seq;
                            self.trace(format_args!(
                                "METAL_QUEUES primary={QUEUE} secondary={id} first_count={} second_count={} first_gpu_ns={} second_gpu_ns={second_gpu}",
                                ring.seq, other.seq, gpu_ns - second_gpu
                            ));
                        }
                        self.trace(format_args!(
                            "RGFX07_IMAGE_BATCH textures={} renders={} writes_only={}",
                            grouped.texture_jobs, grouped.render_jobs, grouped.writes_only,
                        ));
                        self.trace(format_args!(
                            "RGFX07_BATCH groups={} commands={} peak={} bells={} upload={} readback={}",
                            grouped.groups,
                            grouped.commands,
                            grouped.peak,
                            grouped.bells,
                            grouped.upload,
                            grouped.readback
                        ));
                        self.trace(format_args!(
                            "RGFX07 buffers={} fences={fences} submits={} upload={uploaded} readback={downloaded} gpu_ns={gpu_ns} textures={textures} clears={} libraries={libraries} pipelines={pipelines} draws={}",
                            pool.serial, total, objects.clears, objects.draws
                        ));
                    } else {
                        eprintln!(
                            "RGFX05 created={} slots={} submits={} upload={uploaded} readback={downloaded}",
                            pool.serial, pool.granted, ring.seq
                        );
                    }
                    out.write_all(b"RGFXPASS\n")?;
                    out.flush()?;
                    return Ok(());
                }
                _ => return Err("请求格式错误或存在未释放对象".into()),
            }
            out.flush()?;
        }
        Err("连接请求数超出限制".into())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bulk_slots_do_not_overlap_layout_or_surfaces() -> Result<()> {
        let mut pool = Pool::default();
        for i in 0..SLOTS {
            let (id, base, fresh) = pool.allocate_bulk(i, 100 + i as u64, 384000)?;
            assert!(
                fresh
                    && base
                        >= LARGE_START + SURFACES as u64 * metal_wire::SURFACE_BYTES + SIZE as u64
            );
            assert_eq!(pool.range(id, 383996, 4)?, base as usize + 383996);
            assert_eq!(pool.layer_range(true, id, 0, 384000)?, base as usize);
            assert!(pool.layer_range(true, id, 0, 383996).is_err());
            assert!(pool.allocate_bulk(i, 151, 384000).is_err());
        }
        pool.release(100)?;
        let (_, base, fresh) = pool.allocate_bulk(0, 200, metal_wire::BULK_BYTES)?;
        assert!(!fresh);
        assert_eq!(base, BULK_START);
        assert!(pool.range(100, 0, 4).is_err());
        Ok(())
    }

    #[test]
    fn complete_layer_only_and_exact_short_tail() -> Result<()> {
        let mut pool = Pool::default();
        let (normal, _, _) = pool.allocate(65536)?;
        assert!(pool.layer_range(true, normal, 0, 65536).is_err());
        for (n, blocks, last) in [
            (8294400, 16, 430080),
            (2069760, 4, 496896),
            (524288, 1, 524288),
            (524289, 2, 1),
        ] {
            let (id, base, _) = pool.allocate_surface(2, 70, n as u64)?;
            assert_eq!(pool.layer_range(true, id, 0, n)?, base as usize);
            assert!(pool.layer_range(false, id, 0, n).is_err());
            assert!(pool.layer_range(true, id, 1, n - 1).is_err());
            assert!(pool.layer_range(true, id, 0, n + 1).is_err());
            assert!(pool.layer_range(true, id, 0, n - 1).is_err());
            let ranges: Vec<_> = read_blocks(n).collect();
            assert_eq!(ranges.len(), blocks);
            assert_eq!(ranges.last(), Some(&(n - last, last)));
            assert_eq!(ranges.iter().map(|(_, size)| size).sum::<usize>(), n);
            pool.release(id)?;
            assert!(pool.layer_range(true, id, 0, n).is_err());
        }
        Ok(())
    }

    #[test]
    fn wide_readback_slots_are_distinct_and_reusable() -> Result<()> {
        let mut pool = Pool::default();
        let n = 1920 * 1080 * 4;
        assert!(pool.allocate(n).is_err());
        assert!(pool.allocate_surface(SURFACES, 70, n).is_err());
        assert!(
            pool.allocate_surface(0, 70, metal_wire::SURFACE_BYTES + 1)
                .is_err()
        );
        for i in 0..SURFACES {
            let (id, base, fresh) = pool.allocate_surface(i, 70 + i as u64, n)?;
            assert!(fresh);
            assert_eq!(base, LARGE_START + i as u64 * metal_wire::SURFACE_BYTES);
            assert_eq!(
                pool.range(id, n - 430080, 430080)?,
                (base + n - 430080) as usize
            );
            assert!(pool.range(id, n - 430080, 430081).is_err());
            assert!(pool.allocate_surface(i, 85, n).is_err());
        }
        pool.release(70)?;
        let (_, base, fresh) = pool.allocate_surface(0, 85, 2069760)?;
        assert_eq!(base, LARGE_START);
        assert!(!fresh);
        assert!(pool.range(70, 0, 4).is_err());
        assert!(pool.range(85, 2069760, 4).is_err());
        assert!(pool.range(71, 0, n).is_ok());
        Ok(())
    }

    #[test]
    fn validate_copy_and_fill_against_live_ranges() -> Result<()> {
        let mut pool = Pool::default();
        let (src, _, _) = pool.allocate(4096)?;
        let (dst, _, _) = pool.allocate(512)?;
        let mut fill = super::super::packet::fill(1, 3);
        fill[56..64].copy_from_slice(&dst.to_le_bytes());
        fill[64..72].copy_from_slice(&12u64.to_le_bytes());
        fill[72..80].copy_from_slice(&500u64.to_le_bytes());
        validate_blit(&pool, 1, &fill)?;
        let mut copy = fill[..48].to_vec();
        copy[4..8].copy_from_slice(&112u32.to_le_bytes());
        copy[32..40].copy_from_slice(&72u64.to_le_bytes());
        copy.extend(RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER.to_le_bytes());
        copy.extend(0u16.to_le_bytes());
        copy.extend(48u32.to_le_bytes());
        for part in [src, dst, 3584, 0, 512] {
            copy.extend(part.to_le_bytes());
        }
        copy.extend_from_slice(&fill[88..]);
        validate_blit(&pool, 1, &copy)?;
        for (offset, value) in [
            (56, dst),
            (72, 3588),
            (80, 4),
            (88, 516),
            (88, 0),
            (88, 511),
        ] {
            let mut bad = copy.clone();
            bad[offset..offset + 8].copy_from_slice(&value.to_le_bytes());
            assert!(validate_blit(&pool, 1, &bad).is_err());
        }
        pool.release(dst)?;
        pool.allocate(512)?;
        assert!(validate_blit(&pool, 1, &fill).is_err());
        assert!(validate_blit(&pool, 1, &copy).is_err());
        Ok(())
    }
    #[test]
    fn logical_lifetime_and_bounds() -> Result<()> {
        let mut p = Pool::default();
        let (id, a, first) = p.allocate(96)?;
        assert!(first);
        assert_eq!(p.range(id, 95, 1)?, a as usize + 95);
        assert!(p.range(id, 96, 1).is_err());
        assert!(p.range(id, u64::MAX, 4).is_err());
        assert!(p.range(id, 1, 0).is_err());
        p.release(id)?;
        let (next, b, fresh) = p.allocate(32)?;
        assert!(!fresh);
        assert_ne!(next, id);
        assert_eq!(a, b);
        assert!(p.release(id).is_err() && p.range(id, 0, 4).is_err());
        assert!(p.range(next, 32, 4).is_err());
        for _ in 1..SLOTS {
            p.allocate(64)?;
        }
        assert!(p.allocate(64).is_err());
        Ok(())
    }
}
