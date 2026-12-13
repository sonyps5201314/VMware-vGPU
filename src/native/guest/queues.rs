use super::*;

#[derive(Clone, Copy, PartialEq, Eq, Default)]
enum Phase {
    #[default]
    Pending,
    Submitted,
    Complete,
}

fn identity(seed: u8, round: u64, index: usize) -> (u64, u64, u8) {
    let slot = round * 2 + index as u64;
    (
        QUEUE + 2 * index as u64,
        200 + slot,
        seed.wrapping_add((slot as u8).wrapping_mul(29)),
    )
}

impl Native {
    pub(super) fn serve_queues(
        &mut self,
        input: &mut impl Read,
        output: &mut impl Write,
        seed: u8,
    ) -> Result<()> {
        let mut config = [0; 5];
        input.read_exact(&mut config)?;
        let width = usize::from(config[0]);
        let rounds = u32::from_le_bytes(config[1..].try_into()?);
        if !(1..=2).contains(&width) || !(1..=4096).contains(&rounds) {
            return Err("队列数或轮数不合法".into());
        }
        let mut rings = Vec::with_capacity(width);
        for lane in 0..width {
            rings.push(self.setup_queue(lane as u64)?);
        }
        output.write_all(&[seed])?;
        output.flush()?;
        let mut batch = [[0; LEN]; 2];
        let mut first = [0u32; 2];
        let mut elapsed = [0u64; 2];
        let mut inspected = 0u64;
        let mut readback = vec![0; SIZE];
        for round in 1..=u64::from(rounds) {
            // 两条命令全部通过校验后再投递。队列序号相同，缓冲区和命令对象独立。
            for (lane, frame) in batch[..width].iter_mut().enumerate() {
                input.read_exact(frame)?;
                let (queue, cb, value) = identity(seed, round, lane);
                validate_fill(frame, round, value, queue, cb)?;
            }
            for (ring, frame) in rings.iter_mut().zip(&batch) {
                self.post(
                    ring,
                    RGFX_CMD_COMMAND_BUFFER,
                    &frame[size_of::<RgfxMsgHeader>()..],
                )?;
            }

            let mut phases = [Phase::Pending; 2];
            let mut remaining = width;
            let deadline = Instant::now() + Duration::from_secs(5);
            let mut pivot = round as usize % width;
            while remaining > 0 {
                if Instant::now() >= deadline {
                    return Err(format!("第 {round} 轮的队列事件超时").into());
                }
                let mut progress = false;
                for step in 0..width {
                    let lane = (pivot + step) % width;
                    if phases[lane] == Phase::Complete {
                        continue;
                    }
                    let ring = &mut rings[lane];
                    let Some(msg) = self.try_receive(ring)? else {
                        continue;
                    };
                    progress = true;
                    let (header, _) =
                        RgfxMsgHeader::read_from_prefix(&msg).map_err(|_| "事件头不完整")?;
                    let (_, id, value) = identity(seed, round, lane);
                    match header.r#type {
                        RGFX_EVT_CB_SUBMITTED => {
                            let ack = RgfxCbSubmitted::read_from_bytes(&msg)
                                .map_err(|_| "提交事件不完整")?;
                            if phases[lane] != Phase::Pending || ack.cb_obj_id != id {
                                return Err("提交事件错序或对象不符".into());
                            }
                            phases[lane] = Phase::Submitted;
                            output.write_all(&[lane as u8, 1])?;
                            output.write_all(&msg)?;
                        }
                        RGFX_EVT_CB_SCHEDULED => continue,
                        RGFX_EVT_CB_COMPLETE => {
                            let done = RgfxCbComplete::read_from_bytes(&msg)
                                .map_err(|_| "完成事件不完整")?;
                            if phases[lane] != Phase::Submitted
                                || done.cb_obj_id != id
                                || done.status != RGFX_CB_OK
                                || done.error_code != 0
                                || done.gpu_end_ns < done.gpu_start_ns
                            {
                                return Err("GPU 完成事件不符".into());
                            }
                            // 每个环持有各自的 64 KiB 区域，且本轮完成前同一环不接收下一批。
                            unsafe {
                                ptr::copy_nonoverlapping(
                                    self.base.add(ring.sq as usize + 0x40000),
                                    readback.as_mut_ptr(),
                                    SIZE,
                                );
                            }
                            if readback.iter().any(|&v| v != value) {
                                return Err(format!("第 {round} 轮队列 {lane} 数据不一致").into());
                            }
                            if remaining == width {
                                first[lane] += 1;
                            }
                            elapsed[lane] += done.gpu_end_ns - done.gpu_start_ns;
                            inspected += SIZE as u64;
                            remaining -= 1;
                            phases[lane] = Phase::Complete;
                            output.write_all(&[lane as u8, 2])?;
                            output.write_all(&msg)?;
                            output.write_all(&readback[SIZE - 8..])?;
                        }
                        tag => return Err(format!("不支持的队列事件 {tag}").into()),
                    }
                    output.flush()?;
                }
                pivot = (pivot + 1) % width;
                if !progress {
                    std::thread::yield_now();
                }
            }
            let mut ack = [0; 4];
            input.read_exact(&mut ack)?;
            if ack != (round as u32).to_le_bytes() {
                return Err("客体确认的轮号不符".into());
            }
        }
        let mut finish = [0; 9];
        input.read_exact(&mut finish)?;
        if &finish != b"RGFXPASS\n" {
            return Err("缺少客体最终确认".into());
        }
        for (lane, ring) in rings.iter().enumerate() {
            eprintln!(
                "RING {lane} size={DATA} posted={} consumed={}",
                ring.posted, ring.consumed
            );
        }
        eprintln!(
            "RGFX04 queues={width} rounds={rounds} checked={inspected} observed_first={first:?} gpu_ns={elapsed:?}"
        );
        output.write_all(b"RGFXPASS\n")?;
        output.flush()?;
        Ok(())
    }
}
