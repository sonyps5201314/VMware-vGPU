//! 复用 Reims 的布局查询，只在一次宿主提交期间转换显式声明的间接缓冲引用。
use super::*;
use std::collections::BTreeMap;

const SCRATCH: u64 = LARGE_START + SURFACES as u64 * metal_wire::SURFACE_BYTES;
const MAX_WORDS: usize = 64;

#[derive(Clone, PartialEq, Eq, PartialOrd, Ord)]
struct Function {
    library: u64,
    name: Vec<u8>,
}

#[derive(Debug)]
struct Layout {
    size: u64,
    align: u64,
    words: Vec<u64>,
}

impl Layout {
    fn parse(data: &[u8]) -> Option<Self> {
        let (head, tail) = RgfxArgumentLayoutReply::read_from_prefix(data).ok()?;
        let (record, tail) = RgfxArgumentLayoutRecord::read_from_prefix(tail).ok()?;
        let n = head.member_count as usize;
        let stride = size_of::<RgfxArgumentMemberRecord>();
        let expected = size_of::<RgfxArgumentLayoutReply>()
            + size_of::<RgfxArgumentLayoutRecord>()
            + n.checked_mul(stride)?;
        if head.layout_count != 1
            || record.first_member != 0
            || record.member_count != head.member_count
            || n == 0
            || n > MAX_WORDS
            || head.needed != expected as u64
            || expected > data.len()
            || !(8..=SIZE as u64).contains(&record.encoded_length)
            || !record.alignment.is_power_of_two()
            || record.alignment > SIZE as u64
        {
            return None;
        }
        let mut words = BTreeSet::new();
        for bytes in tail[..n * stride].chunks_exact(stride) {
            let m = RgfxArgumentMemberRecord::read_from_bytes(bytes).ok()?;
            if m.kind != RGFX_ARGUMENT_BUFFER
                || m.layout != RGFX_ARGUMENT_NO_LAYOUT
                || m.reserved_2c != 0
                || m.ids_per_element != 1
                || m.size != 8
                || m.count == 0
                || m.count as usize > MAX_WORDS - words.len()
            {
                return None;
            }
            for i in 0..u64::from(m.count) {
                let at = m.offset.checked_add(i.checked_mul(m.stride)?)?;
                if !at.is_multiple_of(8) || at > record.encoded_length - 8 || !words.insert(at) {
                    return None;
                }
            }
        }
        Some(Self {
            size: record.encoded_length,
            align: record.alignment,
            words: words.into_iter().collect(),
        })
    }
}

#[derive(Default)]
pub(super) struct Arguments {
    granted: bool,
    libraries: BTreeSet<u64>,
    pipelines: BTreeMap<u64, Function>,
    layouts: BTreeMap<Function, BTreeMap<u32, Layout>>,
    addresses: BTreeMap<u64, u64>,
    queries: u64,
    draws: u64,
    words: u64,
}

struct Patch {
    position: usize,
    original: u64,
    translated: u64,
}

fn resolve(reads: &BTreeMap<u64, (u64, u64)>, address: u64) -> Result<(u64, u64)> {
    let mut matches = reads.iter().filter_map(|(&id, &(base, len))| {
        let offset = address.checked_sub(base)?;
        (offset < len).then_some((id, offset))
    });
    let found = matches.next().ok_or("参数引用未声明或越过缓冲区")?;
    if matches.next().is_some() {
        return Err("参数引用属于多个缓冲区".into());
    }
    Ok(found)
}

impl Arguments {
    pub(super) fn library(&mut self, id: u64) {
        self.libraries.insert(id);
    }

    pub(super) fn pipeline(&mut self, desc: &RgfxRenderPipelineCreate, data: &[u8]) {
        let start = size_of::<RgfxRenderPipelineCreate>();
        self.pipelines.insert(
            desc.obj_id,
            Function {
                library: desc.vertex_library_obj_id,
                name: data[start..start + desc.vertex_name_len as usize].to_vec(),
            },
        );
    }

    pub(super) fn release(&mut self, id: u64) {
        self.addresses.remove(&id);
        if self.pipelines.remove(&id).is_some() || self.libraries.remove(&id) {
            self.layouts.retain(|key, _| {
                self.libraries.contains(&key.library) || self.pipelines.values().any(|v| v == key)
            });
        }
    }

    pub(super) fn query(
        &mut self,
        device: &mut Native,
        data: &[u8],
        out: &mut impl Write,
    ) -> Result<()> {
        let (mut q, tail) =
            RgfxArgumentLayoutQuery::read_from_prefix(data).map_err(|_| "布局查询头无效")?;
        let key = Function {
            library: q.library_obj_id,
            name: tail
                .get(..q.name_len as usize)
                .ok_or("参数布局函数名不完整")?
                .to_vec(),
        };
        if !self.granted {
            if SCRATCH + SIZE as u64 > device.region_bytes {
                return Err("设备区域不足以保存参数布局".into());
            }
            let grant = RgfxBlockGrant {
                context: 2,
                offset: SCRATCH,
                size: SIZE as u64,
                ..Default::default()
            };
            device.control_post(RGFX_CMD_BLOCK_GRANT, &grant.as_bytes()[16..])?;
            self.granted = true;
        }
        q.reply_offset = SCRATCH;
        let n = usize::try_from(q.reply_length)?;
        if !(4096..=SIZE).contains(&n) {
            return Err("布局回复超过预留范围".into());
        }
        // 该块位于所有图层槽之后，只有控制线程使用它。等待 COMPLETE 后再读取回复。
        let memory = unsafe { device.base.add(SCRATCH as usize) };
        unsafe { ptr::write_bytes(memory, 0, n) };
        let body = [&q.as_bytes()[16..], tail].concat();
        let response = device.call(RGFX_CMD_ARGUMENT_LAYOUT, &body)?;
        let mut done =
            RgfxComplete::read_from_bytes(&response).map_err(|_| "布局回复不是完成记录")?;
        if done.header.r#type != RGFX_EVT_COMPLETE
            || done.header.size as usize != response.len()
            || done.reserved_14 != 0
        {
            return Err("布局回执头错误".into());
        }
        let mut payload = vec![0u8; n];
        unsafe { ptr::copy_nonoverlapping(memory, payload.as_mut_ptr(), n) };
        self.queries += 1;
        if done.status == RGFX_STATUS_OK {
            if let Some(layout) = Layout::parse(&payload) {
                device.trace(format_args!(
                    "ARGUMENT_LAYOUT library={} slot={} size={} alignment={} words={}",
                    key.library,
                    q.buffer_index,
                    layout.size,
                    layout.align,
                    layout.words.len()
                ));
                self.layouts
                    .entry(key)
                    .or_default()
                    .insert(q.buffer_index, layout);
            } else {
                done.status = RGFX_STATUS_REFUSED;
            }
        }
        out.write_all(done.as_bytes())?;
        match done.status {
            RGFX_STATUS_OK => out.write_all(&payload)?,
            RGFX_STATUS_TOO_SMALL => out.write_all(&payload[..8])?,
            status => device.trace(format_args!(
                "ARGUMENT_REFUSED library={} slot={} status={status}",
                q.library_obj_id, q.buffer_index
            )),
        }
        Ok(())
    }

    fn patches(
        &mut self,
        device: &mut Native,
        pool: &Pool,
        bindings: &metal_wire::Bindings,
    ) -> Result<Vec<Patch>> {
        if !bindings.indexed.is_empty() {
            for draw in &bindings.indexed {
                let f = self
                    .pipelines
                    .get(&draw.pipeline)
                    .ok_or("合成管线已经释放")?;
                if self.layouts.contains_key(f) || !bindings.reads.is_empty() {
                    return Err("合成通道不接受间接资源".into());
                }
                let bytes = draw.width * draw.count;
                let pos = pool.range(draw.buffer, draw.offset, bytes)?;
                // 托管区的内容只由本队列更新。逐条验证实际最大索引，不把索引个数当作顶点数。
                let indices =
                    unsafe { std::slice::from_raw_parts(device.base.add(pos), bytes as usize) };
                let last = indices
                    .chunks_exact(draw.width as usize)
                    .map(|v| {
                        if v.len() == 2 {
                            u64::from(u16::from_le_bytes([v[0], v[1]]))
                        } else {
                            u64::from(u32::from_le_bytes([v[0], v[1], v[2], v[3]]))
                        }
                    })
                    .max()
                    .ok_or("空索引")?;
                for &(id, at, stride) in &draw.vertices {
                    pool.range(id, at, (last + 1) * u64::from(stride))?;
                }
            }
            return Ok(Vec::new());
        }
        let function = self
            .pipelines
            .get(&bindings.pipeline)
            .ok_or("参数管线不存在")?;
        let Some(layouts) = self.layouts.get(function) else {
            if bindings.reads.is_empty() {
                return Ok(Vec::new());
            }
            return Err("间接读取没有对应函数布局".into());
        };
        let mut positions = BTreeSet::new();
        let mut patches = Vec::new();
        for (&slot, layout) in layouts {
            let (id, offset) = bindings.vertex[slot as usize].ok_or("未绑定参数缓冲")?;
            if !offset.is_multiple_of(layout.align) || bindings.reads.contains_key(&id) {
                return Err("参数缓冲偏移或引用关系无效".into());
            }
            let base = pool.range(id, offset, layout.size)?;
            for &word in &layout.words {
                let position = base + word as usize;
                if !positions.insert(position) {
                    return Err("重复的参数引用位置".into());
                }
                // 原始值由客体写入。仅在当前函数的布局声明位置读地址，禁止按值扫描常量。
                let original =
                    unsafe { ptr::read_unaligned(device.base.add(position).cast::<u64>()) };
                if original == 0 {
                    continue;
                }
                let (target, delta) = resolve(&bindings.reads, original)?;
                pool.range(target, delta, 1)?;
                let native = match self.addresses.get(&target) {
                    Some(&address) => address,
                    None => {
                        let request = RgfxPagesBufferAddress {
                            obj_id: target,
                            ..Default::default()
                        };
                        let response = device
                            .call(RGFX_CMD_PAGES_BUFFER_ADDRESS, &request.as_bytes()[16..])?;
                        let done = RgfxPagesAnswer::read_from_bytes(&response)
                            .map_err(|_| "缓冲地址回复无效")?;
                        if done.header.r#type != RGFX_EVT_COMPLETE
                            || done.header.size as usize != response.len()
                            || done.reserved_14 != 0
                            || done.status != RGFX_STATUS_OK
                            || done.gpu_address == 0
                        {
                            return Err(format!(
                                "缓冲 {target} 未获得设备地址，状态 {}",
                                done.status
                            )
                            .into());
                        }
                        self.addresses.insert(target, done.gpu_address);
                        done.gpu_address
                    }
                };
                let translated = native.checked_add(delta).ok_or("缓冲地址越界")?;
                patches.push(Patch {
                    position,
                    original,
                    translated,
                });
            }
        }
        Ok(patches)
    }

    pub(super) fn submit(
        &mut self,
        device: &mut Native,
        pool: &Pool,
        packet: &metal_wire::Submission,
        ring: &mut Ring,
        data: &[u8],
        reply: &mut Vec<u8>,
    ) -> Result<()> {
        let changes = if let Some(bindings) = &packet.bindings {
            self.patches(device, pool, bindings)?
        } else {
            Vec::new()
        };
        // 一个会话同一时间只投递一条托管绘图。真实地址只在宿主的这次执行期间使用。
        for item in &changes {
            unsafe {
                ptr::write_unaligned(
                    device.base.add(item.position).cast::<u64>(),
                    item.translated,
                )
            };
        }
        device.submit_blit(ring, data, reply, Some(packet.id))?;
        for item in &changes {
            unsafe {
                ptr::write_unaligned(device.base.add(item.position).cast::<u64>(), item.original)
            };
        }
        if !changes.is_empty() {
            self.draws += 1;
            self.words += changes.len() as u64;
        }
        Ok(())
    }

    pub(super) fn report(&self, device: &Native) {
        if self.queries != 0 {
            device.trace(format_args!(
                "METAL_ARGUMENTS queries={} draws={} references={}",
                self.queries, self.draws, self.words
            ));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> Vec<u8> {
        let h = RgfxArgumentLayoutReply {
            needed: 88,
            layout_count: 1,
            member_count: 1,
        };
        let l = RgfxArgumentLayoutRecord {
            encoded_length: 16,
            alignment: 8,
            first_member: 0,
            member_count: 1,
        };
        let b = RgfxArgumentMemberRecord {
            id: 0,
            count: 2,
            ids_per_element: 1,
            kind: RGFX_ARGUMENT_BUFFER,
            stride: 8,
            size: 8,
            layout: RGFX_ARGUMENT_NO_LAYOUT,
            ..Default::default()
        };
        [h.as_bytes(), l.as_bytes(), b.as_bytes()].concat()
    }

    #[test]
    fn layout_needs_complete_disjoint_buffer_words() {
        let data = sample();
        assert_eq!(Layout::parse(&data).unwrap().words, [0, 8]);
        for n in 0..data.len() {
            assert!(Layout::parse(&data[..n]).is_none())
        }
        for at in [0, 8, 12, 24, 32, 36, 44, 48, 52, 56, 64, 72, 80, 84] {
            let mut bad = data.clone();
            bad[at] ^= 1;
            assert!(Layout::parse(&bad).is_none(), "字段 {at}");
        }
        let mut bad = data;
        bad[64..72].fill(0);
        assert!(Layout::parse(&bad).is_none());
    }

    #[test]
    fn indirect_offsets_must_name_one_declared_buffer() {
        let mut refs = BTreeMap::from([(5, (4096, 48)), (6, (8192, 96))]);
        assert_eq!(resolve(&refs, 8192 + 24).unwrap(), (6, 24));
        for offset in [0, 4095, 4144, 8288, u64::MAX] {
            assert!(resolve(&refs, offset).is_err())
        }
        refs.insert(7, (8192 + 8, 32));
        assert!(resolve(&refs, 8192 + 24).is_err());
    }

    #[test]
    fn release_keeps_layout_while_pipeline_retains_function() {
        let mut state = Arguments::default();
        let f = Function {
            library: 1,
            name: b"vertex".to_vec(),
        };
        state.library(1);
        state
            .layouts
            .entry(f.clone())
            .or_default()
            .insert(0, Layout::parse(&sample()).unwrap());
        state.pipelines.insert(2, f.clone());
        state.pipelines.insert(3, f);
        state.addresses.insert(4, 1);
        state.release(1);
        state.release(2);
        state.release(4);
        assert!(state.addresses.is_empty());
        assert_eq!(state.layouts.len(), 1);
        state.release(3);
        assert!(state.layouts.is_empty());
    }
}
