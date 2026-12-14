//! 将同一队列上互不依赖的命令放入一次提交。只有显式读回时才传输目标缓冲区。
use super::*;
use std::ops::Range;

const MAX_JOBS: usize = 8;

#[derive(Default)]
pub(super) struct Totals {
    pub groups: usize,
    pub commands: usize,
    pub peak: usize,
    pub bells: usize,
    pub upload: usize,
    pub readback: usize,
    pub gpu_ns: u64,
    pub texture_jobs: usize,
    pub render_jobs: usize,
    pub writes_only: usize,
}

pub(super) struct Job<'a> {
    id: u64,
    cmd: &'a [u8],
    source: Option<(Range<usize>, &'a [u8])>,
    target: Option<Range<usize>>,
    texture: Option<u64>,
}

fn record<'a>(bytes: &mut &'a [u8]) -> Result<(u32, &'a [u8])> {
    let (header, rest) = bytes.split_at_checked(8).ok_or("批次记录头截断")?;
    let tag = u32::from_le_bytes(header[..4].try_into()?);
    let length = u32::from_le_bytes(header[4..].try_into()?) as usize;
    let (payload, remaining) = rest.split_at_checked(length).ok_or("批次记录截断")?;
    *bytes = remaining;
    Ok((tag, payload))
}

fn range(pool: &Pool, span: &metal_wire::Span, data: &[u8]) -> Result<Range<usize>> {
    if data.len() < 12
        || data[..8] != span.id.to_le_bytes()
        || data[8..12] != span.offset.to_le_bytes()
    {
        return Err("批次缓冲区或偏移与命令不一致".into());
    }
    let position = pool.range(span.id, span.offset.into(), span.len.into())?;
    Ok(position..position + span.len as usize)
}

fn independent(jobs: &[Job<'_>], upcoming: &Job<'_>) -> bool {
    let conflict = |a: &Range<usize>, b: &Range<usize>| a.start < b.end && b.start < a.end;
    let touched = |r: &Range<usize>| {
        upcoming.target.as_ref().is_some_and(|t| conflict(r, t))
            || upcoming
                .source
                .as_ref()
                .is_some_and(|(s, _)| conflict(r, s))
    };
    jobs.iter().all(|job| {
        (upcoming.texture.is_none() || job.texture != upcoming.texture)
            && job.target.as_ref().is_none_or(|t| !touched(t))
            && job.source.as_ref().is_none_or(|(s, _)| !touched(s))
    })
}

pub(super) fn plan<'a>(
    mut bytes: &'a [u8],
    pool: &Pool,
    objects: &mut metal_wire::Table,
    previous: u64,
) -> Result<Vec<Job<'a>>> {
    if bytes.len() > SIZE || previous >= objects.command_limit() {
        return Err("批次长度或序号超过队列上限".into());
    }
    let mut jobs = Vec::with_capacity(MAX_JOBS);
    while !bytes.is_empty() {
        if jobs.len() == MAX_JOBS {
            return Err("一批至多八条命令".into());
        }
        let (tag, payload) = record(&mut bytes)?;
        let (upload, (op, cmd)) = if tag == 3 {
            (Some(payload), record(&mut bytes)?)
        } else {
            (None, (tag, payload))
        };
        if op != 5
            || !matches!(
                cmd.len(),
                112 | 120 | 128 | 136 | 200 | 312 | 344 | 504 | 808 | 968
            )
        {
            return Err("不支持的批次命令".into());
        }
        let seq = previous + 1 + jobs.len() as u64;
        let depth = objects.depth.attachments;
        let packet = objects.decode(seq, cmd)?;
        if packet.bindings.is_some() || objects.depth.attachments != depth {
            return Err("运行时管线和深度附件需要单独提交".into());
        }
        let source = match (packet.src, upload) {
            (Some(src), Some(data)) if data.len() == 12 + src.len as usize => {
                Some((range(pool, &src, data)?, &data[12..]))
            }
            (None, None) => None,
            _ => return Err("批次上传长度或类型不符".into()),
        };
        let target = if let Some(dst) = packet.dst {
            let (op, query) = record(&mut bytes)?;
            if op != 4
                || query.len() != 16
                || dst.len as usize > SIZE
                || query[12..] != dst.len.to_le_bytes()
            {
                return Err("批次回读范围不符".into());
            }
            Some(range(pool, &dst, query)?)
        } else {
            None
        };
        let job = Job {
            id: packet.id,
            cmd,
            source,
            target,
            texture: packet.texture,
        };
        if !independent(&jobs, &job) {
            return Err("批次存在缓冲区依赖".into());
        }
        jobs.push(job);
    }
    if jobs.len() < 2 {
        return Err("批次不足两条命令".into());
    }
    Ok(jobs)
}

impl Native {
    pub(super) fn submit_group(
        &self,
        ring: &mut Ring,
        jobs: &[Job<'_>],
        totals: &mut Totals,
    ) -> Result<Vec<u8>> {
        let mut staged = *ring;
        let first = ring.seq + 1;
        for job in jobs {
            self.stage(&mut staged, RGFX_CMD_COMMAND_BUFFER, &job.cmd[16..])?;
        }
        for job in jobs {
            if let Some((r, src)) = &job.source {
                // 区间已经通过池表核对，批内没有相交区间，前一批已全部回收。
                unsafe {
                    ptr::copy_nonoverlapping(src.as_ptr(), self.base.add(r.start), r.len());
                }
                totals.upload += r.len();
            }
        }
        *ring = staged;
        self.publish(ring);
        totals.bells += 1;

        let deadline = Instant::now() + Duration::from_secs(5);
        let mut replies = [None; MAX_JOBS];
        let mut remaining = jobs.len();
        while remaining != 0 {
            if Instant::now() >= deadline {
                return Err("等待批次完成超时".into());
            }
            let Some(message) = self.try_receive_from(ring, first)? else {
                std::thread::yield_now();
                continue;
            };
            let (head, _) =
                RgfxMsgHeader::read_from_prefix(&message).map_err(|_| "批次事件头截断")?;
            if head.r#type == RGFX_EVT_CB_SCHEDULED {
                continue;
            }
            let done = RgfxCbComplete::read_from_bytes(&message).map_err(|_| "批次完成记录截断")?;
            let index = (head.seqno - first) as usize;
            if head.r#type != RGFX_EVT_CB_COMPLETE
                || done.cb_obj_id != jobs[index].id
                || done.status != RGFX_CB_OK
                || done.error_code != 0
                || done.gpu_end_ns < done.gpu_start_ns
                || replies[index].is_some()
            {
                return Err("批次完成对象、状态或时间戳错误".into());
            }
            totals.gpu_ns += done.gpu_end_ns - done.gpu_start_ns;
            replies[index] = Some(done);
            remaining -= 1;
        }
        let mut result = Vec::new();
        for (index, job) in jobs.iter().enumerate() {
            if job.source.is_some() {
                result.push(3);
            }
            result.extend_from_slice(
                replies[index]
                    .as_ref()
                    .ok_or("批次完成记录缺失")?
                    .as_bytes(),
            );
            // 没有在途写入，按原始提交顺序提供每条命令对应的回读。
            if let Some(dst) = &job.target {
                let bytes =
                    unsafe { std::slice::from_raw_parts(self.base.add(dst.start), dst.len()) };
                result.extend_from_slice(bytes);
                totals.readback += dst.len();
            } else {
                totals.writes_only += 1;
            }
            totals.texture_jobs += usize::from(job.texture.is_some());
            totals.render_jobs += usize::from(matches!(job.cmd.len(), 344 | 504 | 808 | 968));
        }
        totals.groups += 1;
        totals.commands += jobs.len();
        totals.peak = totals.peak.max(jobs.len());
        Ok(result)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packet(positions: &[u64]) -> Vec<u8> {
        let mut data = Vec::new();
        for (i, &offset) in positions.iter().enumerate() {
            let mut fill = metal_wire::tests::fill(9 + i as u64);
            fill[80..88].copy_from_slice(&offset.to_le_bytes());
            fill[88..96].copy_from_slice(&256u64.to_le_bytes());
            data.extend(5u32.to_le_bytes());
            data.extend((fill.len() as u32).to_le_bytes());
            data.extend(fill);
            data.extend([4_u32, 16].as_bytes());
            data.extend((QUEUE + 9).to_le_bytes());
            data.extend([offset as u32, 256].as_bytes());
        }
        data
    }

    fn validate(data: &[u8]) -> Result<usize> {
        let mut pool = Pool::default();
        let mut table = metal_wire::Table::default();
        for i in 1..=8 {
            let fence = RgfxObjectCreate {
                header: RgfxMsgHeader {
                    r#type: RGFX_CMD_FENCE_CREATE,
                    size: 24,
                    seqno: 0,
                },
                obj_id: QUEUE + i,
            };
            table.create(fence.as_bytes())?;
        }
        let buffer = RgfxBufferOverHostMemory {
            header: RgfxMsgHeader {
                r#type: RGFX_CMD_BUFFER_OVER_HOST_MEMORY,
                size: 56,
                seqno: 0,
            },
            obj_id: QUEUE + 9,
            region_offset: metal_wire::INPUT,
            length: SIZE as u64,
            ..Default::default()
        };
        table.create(buffer.as_bytes())?;
        pool.allocate_named(buffer.length, Some(buffer.obj_id))?;
        Ok(plan(data, &pool, &mut table, 8)?.len())
    }

    #[test]
    fn reject_overlap_invalid_records_and_bad_batch_limits() -> Result<()> {
        let positions: Vec<_> = (0..9).map(|i| i * 256).collect();
        assert_eq!(validate(&packet(&positions[..8]))?, 8);
        assert!(validate(&packet(&positions)).is_err());
        assert!(validate(&packet(&[0])).is_err());
        assert!(validate(&packet(&[0, 252])).is_err());
        assert!(validate(&packet(&[0, 256, 0])).is_err());
        assert!(validate(&packet(&[0, 65536])).is_err());
        let good = packet(&[0, 256]);
        for n in 0..good.len() {
            assert!(validate(&good[..n]).is_err());
        }
        for i in [0, 4, 8, 16, 37, 136, 140, 144, 152, 156, 160, 164, 312, 316] {
            let mut bad = good.clone();
            bad[i] ^= 1;
            assert!(validate(&bad).is_err(), "未拦截第 {i} 字节");
        }
        Ok(())
    }

    #[test]
    fn texture_identity_delimits_batches_even_without_buffer_access() {
        let render = |texture| Job {
            id: 1,
            cmd: &[],
            source: None,
            target: None,
            texture: Some(texture),
        };
        let group = [render(7), render(8)];
        assert!(independent(&group, &render(9)));
        assert!(!independent(&group, &render(7)));
        let mut read = render(8);
        read.target = Some(512..1024);
        assert!(!independent(&group, &read));
        let mut upload = render(7);
        upload.source = Some((32..64, &[]));
        assert!(!independent(&group, &upload));
        assert!(independent(&[upload], &read));
    }

    #[test]
    fn test_overlap_in_both_copy_directions() {
        let copy = |src: usize, dst: usize| Job {
            id: 1,
            cmd: &[],
            source: Some((src..src + 16, &[])),
            target: Some(dst..dst + 16),
            texture: None,
        };
        let group = [copy(0, 64)];
        assert!(independent(&group, &copy(16, 80)));
        for (src, dst) in [(12, 80), (64, 128), (32, 8), (32, 60)] {
            assert!(!independent(&group, &copy(src, dst)));
        }
    }
}
