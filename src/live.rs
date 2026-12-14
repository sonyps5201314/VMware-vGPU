//! 长连接工作线程只持有当前队列的状态。槽位复用时重建设备，旧编号永久失效。
use super::{FrameSink, Frames, Native, OPEN, Replies, Requests, connect, read_request, u32_at};
use sha2::{Digest, Sha256};
use std::{
    error::Error,
    io::{self, Cursor, Read, Write},
    net::{Shutdown, TcpStream},
    sync::{
        Arc, Mutex,
        atomic::{AtomicU32, Ordering},
        mpsc,
    },
    thread,
    time::Duration,
};
use vmware_vgpu::native::{OutputLink, READ_CHUNK, SURFACE_BYTES};

const PROFILE: usize = 11688;
const STEP: u32 = 4;
type Link = Arc<Mutex<TcpStream>>;

fn seed_for(first: u8, token: u32) -> u8 {
    let id = token - 1;
    first + 17 * (((id % STEP + id / STEP) % STEP) as u8)
}

fn profile(seed: u8) -> Result<Vec<u8>, Box<dyn Error>> {
    let mut device = Native::open(128, 96)?;
    let data = [OPEN, b"\x06\0\0\0\0\0\0\0"].concat();
    let mut reply = Vec::new();
    device.serve_probe(&mut data.as_slice(), &mut reply, seed)?;
    if reply.len() != PROFILE + 10 || reply[0] != seed || !reply.ends_with(b"RGFXPASS\n") {
        return Err("持续服务无法读取设备能力页".into());
    }
    Ok(reply[1..1 + PROFILE].to_vec())
}

struct Job {
    token: u32,
    input: mpsc::Receiver<Vec<u8>>,
    rejected: Arc<AtomicU32>,
}

struct LiveOutput<'a> {
    wire: Replies<TcpStream>,
    seed: u8,
    profile: &'a [u8],
    count: u32,
    bytes: u64,
    sending: bool,
}

impl FrameSink for LiveOutput<'_> {
    fn send(&mut self, data: &[u8]) -> io::Result<()> {
        // 应用已经从服务读过预取的能力页，每个实际设备都需与它匹配。
        match self.count {
            0 if data != [self.seed] => return Err(io::Error::other("设备种子不一致")),
            1 if data != self.profile => return Err(io::Error::other("设备能力页变化")),
            0 | 1 => (),
            _ => {
                self.sending = true;
                self.wire.send(data)?;
                self.sending = false;
            }
        }
        self.bytes += data.len() as u64;
        self.count += 1;
        Ok(())
    }
}

fn process(
    job: Job,
    first: u8,
    caps: &[u8],
    link: &Link,
    isolate: bool,
    output: Option<&OutputLink>,
) -> Result<(), Box<dyn Error>> {
    let token = job.token;
    let seed = seed_for(first, token);
    let mut device = Native::open(128, 96)?;
    device.set_trace_slot(token);
    if let Some(display) = output {
        device.attach_output(display);
    }
    let mut input = Requests {
        current: Cursor::new(OPEN.to_vec()),
        packets: job.input,
        cancelled: false,
        live: true,
    };
    let mut out = Frames {
        link: LiveOutput {
            wire: Replies {
                stream: link.clone(),
                slot: token,
                seq: 2,
            },
            profile: caps,
            seed,
            count: 0,
            bytes: 0,
            sending: false,
        },
        pending: Vec::new(),
        count: 0,
    };
    let result = device.serve_live(&mut input, &mut out, seed);
    let aborted = input.cancelled;
    if aborted {
        if result.is_ok() || !out.pending.is_empty() {
            return Err("取消时工作线程状态错误".into());
        }
    } else if let Err(err) = result {
        // 握手、共享连接的写入或收包中断依然终止整条链路。已经完整接收的工作
        // 在独立设备里失败时，先释放设备再通知客体，该编号不再接受任何请求。
        let packet = input.current.get_ref();
        if !isolate
            || out.link.count < 2
            || out.link.sending
            || packet.len() < 8
            || input.current.position() != packet.len() as u64
        {
            return Err(err);
        }
        drop(device);
        job.rejected.store(token, Ordering::Release);
        eprintln!(
            "LIVE_REJECT token={token} seq={} op={} down={} error={err}",
            out.link.wire.seq,
            u32_at(packet),
            out.link.bytes
        );
        out.link.wire.send(&[])?;
        return Ok(());
    } else {
        out.flush()?;
    }
    drop(device);
    if aborted {
        out.link.wire.send(&[])?;
    }
    eprintln!(
        "LIVE_RELEASE token={token} seed={seed} frames={} down={} cancelled={} thread={:?}",
        out.link.wire.seq,
        out.link.bytes,
        u8::from(aborted),
        thread::current().id()
    );
    Ok(())
}

struct Lane {
    token: u32,
    next: u32,
    jobs: mpsc::SyncSender<Job>,
    input: Option<mpsc::SyncSender<Vec<u8>>>,
    rejected: Arc<AtomicU32>,
    digest: Sha256,
    expanded: u64,
    bytes: u64,
}

impl Lane {
    fn new(slot: u32, jobs: mpsc::SyncSender<Job>) -> Self {
        Self {
            token: slot,
            next: 2,
            jobs,
            input: None,
            rejected: Arc::new(AtomicU32::new(0)),
            digest: Sha256::new(),
            expanded: 0,
            bytes: 0,
        }
    }
    fn accept(&mut self, token: u32, seq: u32, packet: Vec<u8>, end: bool) -> io::Result<()> {
        if token != self.token || seq != self.next || seq == u32::MAX {
            return Err(io::Error::other("持续队列编号过期或序号不连续"));
        }
        let frames = if (packet.len() == 24 && u32_at(&packet) == 9)
            || (packet.len() >= 88 && u32_at(&packet) == 12)
        {
            let len = u32_at(&packet[20..]);
            if u32_at(&packet[16..]) != 0 || !(65537..=SURFACE_BYTES as u32).contains(&len) {
                return Err(io::Error::other("批量回读的起点或长度无效"));
            }
            len.div_ceil(READ_CHUNK as u32)
        } else {
            1
        };
        let next = self
            .next
            .checked_add(frames)
            .filter(|&after| end || after < u32::MAX)
            .ok_or_else(|| io::Error::other("回读帧序号溢出"))?;
        if self.input.is_none() {
            let (tx, input) = mpsc::sync_channel(1);
            self.jobs
                .try_send(Job {
                    token,
                    input,
                    rejected: self.rejected.clone(),
                })
                .map_err(|_| io::Error::other("持续服务工作线程不可用"))?;
            self.input = Some(tx);
            self.digest = Sha256::new();
            self.digest.update(OPEN);
            self.expanded = OPEN.len() as u64;
            self.bytes = self.expanded;
        }
        self.bytes += packet.len() as u64;
        let expanded = if packet.len() >= 8 && u32_at(&packet) == 8 {
            &packet[8..]
        } else {
            &packet[..]
        };
        self.digest.update(expanded);
        self.expanded += expanded.len() as u64;
        self.input
            .as_ref()
            .unwrap()
            .try_send(packet)
            .map_err(io::Error::other)?;
        self.next = next;
        if end {
            let hash = self
                .digest
                .finalize_reset()
                .iter()
                .map(|value| format!("{value:02x}"))
                .collect::<String>();
            eprintln!(
                "LIVE_STREAM token={token} frames={} up={} expanded={} sha256={hash}",
                self.next, self.bytes, self.expanded
            );
            self.retire()?;
        }
        Ok(())
    }

    fn retire(&mut self) -> io::Result<()> {
        self.input.take();
        self.next = 2;
        self.token = self
            .token
            .checked_add(STEP)
            .ok_or_else(|| io::Error::other("队列编号用尽"))?;
        Ok(())
    }

    fn reap(&mut self) -> io::Result<bool> {
        if self.input.is_some() && self.rejected.load(Ordering::Acquire) == self.token {
            self.retire()?;
            return Ok(true);
        }
        Ok(false)
    }
}

fn dispatch(
    conn: &mut impl Read,
    mut lanes: Vec<Lane>,
    control: &mut impl FrameSink,
    output: Option<&OutputLink>,
) -> io::Result<(u64, u64)> {
    let mut sessions = 0;
    let mut pings = 0;
    loop {
        let mut header = [0; 12];
        conn.read_exact(&mut header)?;
        for lane in &mut lanes {
            sessions += u64::from(lane.reap()?);
        }
        let token = u32_at(&header);
        let seq = u32_at(&header[4..]);
        let size = u32_at(&header[8..]) as usize;
        if token == 0 {
            match (seq, size) {
                (0, 0) if lanes.iter().all(|lane| lane.input.is_none()) => {
                    return Ok((sessions, pings));
                }
                (1, 0) => {
                    control.send(&[])?;
                    pings += 1;
                    continue;
                }
                (2, 80..=16432) if size.is_multiple_of(16) => {
                    let port = output.ok_or_else(|| io::Error::other("会话未协商主屏输出"))?;
                    let mut packet = vec![0; size];
                    conn.read_exact(&mut packet)?;
                    let ack = port
                        .program(&packet)
                        .map_err(|e| io::Error::other(e.to_string()))?;
                    control.send(&ack)?;
                    continue;
                }
                _ => return Err(io::Error::other("仍有活动队列或控制请求无效")),
            }
        }
        let index = ((token - 1) % STEP) as usize;
        let lane = lanes
            .get_mut(index)
            .ok_or_else(|| io::Error::other("槽位超出范围"))?;
        let (packet, end) = read_request(conn, size, true)?;
        lane.accept(token, seq, packet, end)?;
        sessions += u64::from(end);
    }
}

pub fn run(seed: u8, mut args: impl Iterator<Item = String>) -> Result<(), Box<dyn Error>> {
    let count = args.next().ok_or("缺少最大并发数")?.parse::<u32>()?;
    if !(1..=STEP).contains(&count) || !(1..=76).contains(&seed) {
        return Err("持续服务的种子或并发数不合法".into());
    }
    let mut conn = connect(args)?;
    let mut hello = [0; 11];
    conn.read_exact(&mut hello)?;
    let isolate = matches!(
        &hello[..7],
        b"RGFXM3\n"
            | b"RGFXM4\n"
            | b"RGFXM5\n"
            | b"RGFXM6\n"
            | b"RGFXM7\n"
            | b"RGFXM8\n"
            | b"RGFXM9\n"
    );
    if (!isolate && &hello[..7] != b"RGFXM2\n") || u32_at(&hello[7..]) != count {
        return Err("持续服务握手不匹配".into());
    }
    conn.set_read_timeout(Some(Duration::from_secs(45)))?;
    let link = Arc::new(Mutex::new(conn.try_clone()?));
    let caps = Arc::new(profile(seed)?);
    let mut control = Replies {
        stream: link.clone(),
        slot: 0,
        seq: 0,
    };
    control.send(&[seed])?;
    control.send(&caps)?;
    let display = (&hello[..7] == b"RGFXM9\n")
        .then(OutputLink::start)
        .transpose()?;
    let mut workers = Vec::new();
    let mut lanes = Vec::new();
    for slot in 1..=count {
        let (jobs, rx) = mpsc::sync_channel(1);
        lanes.push(Lane::new(slot, jobs));
        let stream = link.clone();
        let stop = conn.try_clone()?;
        let profile = caps.clone();
        let output = display.as_ref().map(|(port, _)| port.clone());
        workers.push(
            thread::Builder::new()
                .name(format!("live-{slot}"))
                .spawn(move || {
                    while let Ok(job) = rx.recv() {
                        if let Err(e) =
                            process(job, seed, &profile, &stream, isolate, output.as_ref())
                        {
                            let _ = stop.shutdown(Shutdown::Both);
                            return Err(format!("队列 {slot} 处理失败 {e}"));
                        }
                    }
                    Ok(())
                })?,
        );
    }
    let result = dispatch(
        &mut conn,
        lanes,
        &mut control,
        display.as_ref().map(|(port, _)| port),
    );
    let all: Vec<_> = workers.into_iter().map(|t| t.join()).collect();
    if let Some((port, thread)) = display {
        drop(port);
        thread.join().map_err(|_| "主屏输出线程退出异常")?;
    }
    for r in all {
        r.map_err(|_| "持续服务工作线程异常退出")??;
    }
    let (sessions, pings) = result?;
    control.send(b"RGFXSTOP\n")?;
    conn.shutdown(Shutdown::Write)?;
    eprintln!("LIVE_STOP sessions={sessions} pings={pings}");
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    const END: &[u8] = b"\x06\0\0\0\0\0\0\0";

    fn read_layer(offset: u32, bytes: u32) -> Vec<u8> {
        [9, 16, 70, 0, offset, bytes]
            .into_iter()
            .flat_map(u32::to_le_bytes)
            .collect()
    }

    #[test]
    fn only_live_full_layer_requests_can_reserve_reply_sequences() {
        let data = read_layer(0, 8294400);
        assert!(read_request(&mut &data[..], 24, false).is_err());
        for size in [23, 25] {
            let mut bad = data.clone();
            bad.resize(size, 0);
            bad[4] = (size - 8) as u8;
            assert!(read_request(&mut &bad[..], size, true).is_err());
        }
        let mut bad = data.clone();
        bad[4] = 15;
        assert!(read_request(&mut &bad[..], 24, true).is_err());
        let (tx, rx) = mpsc::sync_channel(1);
        let mut lane = Lane::new(1, tx);
        for (offset, bytes) in [
            (1, 8294400),
            (0, 0),
            (0, 65536),
            (0, 16777217),
            (0, u32::MAX),
        ] {
            assert!(lane.accept(1, 2, read_layer(offset, bytes), false).is_err());
        }
        for seq in [u32::MAX - 16, u32::MAX - 15, u32::MAX] {
            lane.next = seq;
            assert!(lane.accept(1, seq, data.clone(), false).is_err());
        }
        assert!(rx.try_recv().is_err());
    }

    #[test]
    fn primary_frame_uses_the_full_reply_range() {
        let (tx, rx) = mpsc::sync_channel(1);
        let mut lane = Lane::new(1, tx);
        let mut packet = vec![0u8; 88];
        packet[..4].copy_from_slice(&12u32.to_le_bytes());
        packet[4..8].copy_from_slice(&80u32.to_le_bytes());
        packet[20..24].copy_from_slice(&11590656u32.to_le_bytes());
        assert!(read_request(&mut &packet[..], packet.len(), false).is_err());
        let (request, end) = read_request(&mut &packet[..], packet.len(), true).unwrap();
        lane.accept(1, 2, request, end).unwrap();
        let job = rx.recv().unwrap();
        assert_eq!(job.input.recv().unwrap(), packet);
        assert!(lane.accept(1, 24, Vec::new(), true).is_err());
        lane.accept(1, 25, Vec::new(), true).unwrap();
        for bad in [80, 89, 96, 104, 119, 16488] {
            let mut test = packet.clone();
            test.resize(bad, 0);
            test[4..8].copy_from_slice(&((bad - 8) as u32).to_le_bytes());
            assert!(read_request(&mut &test[..], bad, true).is_err());
        }
    }

    #[test]
    fn cancel_after_last_block_then_reuse_same_lane() {
        for (bytes, frames) in [
            (65537, 1),
            (524288, 1),
            (524289, 2),
            (2069760, 4),
            (8294400, 16),
            (16777216, 32),
        ] {
            let (tx, rx) = mpsc::sync_channel(1);
            let mut lane = Lane::new(1, tx);
            let data = read_layer(0, bytes);
            lane.accept(1, 2, data.clone(), false).unwrap();
            let job = rx.try_recv().unwrap();
            assert_eq!(job.input.try_recv().unwrap(), data);
            assert!(lane.accept(1, 1 + frames, Vec::new(), true).is_err());
            lane.accept(1, 2 + frames, Vec::new(), true).unwrap();
            assert!(job.input.try_recv().unwrap().is_empty());
            assert!(lane.accept(1, 2, END.to_vec(), true).is_err());
            lane.accept(5, 2, END.to_vec(), true).unwrap();
            assert_eq!(rx.try_recv().unwrap().token, 5);
        }
    }

    fn packet(token: u32, seq: u32, body: &[u8]) -> Vec<u8> {
        [
            token.to_le_bytes().as_slice(),
            &seq.to_le_bytes(),
            &(body.len() as u32).to_le_bytes(),
            body,
        ]
        .concat()
    }

    #[test]
    fn reject_old_and_skipped_generations() {
        let (tx, rx) = mpsc::sync_channel(1);
        let mut lane = Lane::new(2, tx);
        lane.accept(2, 2, END.to_vec(), true).unwrap();
        let job = rx.try_recv().unwrap();
        assert_eq!(job.token, 2);
        assert_eq!(job.input.try_recv().unwrap(), END);
        for (token, seq) in [(2, 2), (2, 3), (3, 2), (10, 2), (6, 3)] {
            assert!(lane.accept(token, seq, END.to_vec(), true).is_err());
            assert!(rx.try_recv().is_err());
        }
        lane.accept(6, 2, Vec::new(), true).unwrap();
        let next = rx.try_recv().unwrap();
        assert_eq!(next.token, 6);
        assert!(next.input.try_recv().unwrap().is_empty());
        assert_eq!(lane.token, 10);
        assert_eq!(seed_for(36, 10), 87);
    }

    #[test]
    fn rejected_job_releases_only_its_generation() {
        let (a, ax) = mpsc::sync_channel(1);
        let (b, bx) = mpsc::sync_channel(1);
        let mut first = Lane::new(1, a);
        let mut other = Lane::new(2, b);
        first.accept(1, 2, read_layer(0, 8294400), false).unwrap();
        other.accept(2, 2, read_layer(0, 524289), false).unwrap();
        let job = ax.recv().unwrap();
        let peer = bx.recv().unwrap();
        assert!(!first.reap().unwrap());
        assert_eq!(peer.input.recv().unwrap(), read_layer(0, 524289));
        job.rejected.store(job.token, Ordering::Release);
        assert!(first.reap().unwrap());
        assert!(!first.reap().unwrap());
        assert!(!other.reap().unwrap());
        assert_eq!((first.token, first.next), (5, 2));
        assert_eq!((other.token, other.next), (2, 4));
        assert!(first.accept(1, 18, END.to_vec(), true).is_err());
        first.accept(5, 2, read_layer(0, 524289), false).unwrap();
        let replacement = ax.recv().unwrap();
        assert_eq!(replacement.token, 5);
        assert_eq!(replacement.input.recv().unwrap(), read_layer(0, 524289));
        assert!(!first.reap().unwrap());
        other.accept(2, 4, END.to_vec(), true).unwrap();
        assert_eq!(peer.input.recv().unwrap(), END);
        first.accept(5, 4, END.to_vec(), true).unwrap();
        replacement.rejected.store(5, Ordering::Release);
        assert!(!first.reap().unwrap());
        assert_eq!(first.token, 9);
    }

    #[test]
    fn channel_close_is_not_a_device_rejection() {
        let (tx, packets) = mpsc::channel();
        drop(tx);
        let mut input = Requests {
            current: Cursor::new(END.to_vec()),
            packets,
            cancelled: false,
            live: true,
        };
        input.read_exact(&mut [0; 8]).unwrap();
        assert!(input.read_exact(&mut [0; 8]).is_err());
        assert!(!input.cancelled);
        assert!(input.current.get_ref().is_empty());
    }

    #[test]
    fn rejected_job_does_not_block_idle_stop() {
        let (tx, rx) = mpsc::sync_channel(1);
        let mut lane = Lane::new(3, tx);
        lane.accept(3, 2, read_layer(0, 65537), false).unwrap();
        rx.recv().unwrap().rejected.store(3, Ordering::Release);
        let input = [packet(0, 1, &[]), packet(0, 0, &[])].concat();
        let mut answer = Vec::new();
        assert_eq!(
            dispatch(&mut &input[..], vec![lane], &mut answer, None).unwrap(),
            (1, 1)
        );
    }

    #[test]
    fn heartbeat_and_idle_stop_without_device() {
        let (jobs, rx) = mpsc::sync_channel(1);
        let mut ctrl = Vec::new();
        let bytes = [packet(0, 1, &[]), packet(0, 1, &[]), packet(0, 0, &[])].concat();
        let stats = dispatch(&mut &bytes[..], vec![Lane::new(1, jobs)], &mut ctrl, None).unwrap();
        assert_eq!(stats, (0, 2));
        assert_eq!(ctrl, vec![0; 8]);
        assert!(rx.try_recv().is_err());
    }

    #[test]
    fn no_drain_with_incomplete_client_or_invalid_control() {
        let work = b"\x02\0\0\0\x08\0\0\0abcdefgh";
        for bytes in [
            packet(0, 1, END),
            packet(0, 2, &[]),
            packet(2, 2, END),
            [packet(1, 2, work), packet(0, 0, &[])].concat(),
        ] {
            let (jobs, _rx) = mpsc::sync_channel(1);
            assert!(
                dispatch(
                    &mut &bytes[..],
                    vec![Lane::new(1, jobs)],
                    &mut Vec::new(),
                    None
                )
                .is_err()
            );
        }
    }
}
