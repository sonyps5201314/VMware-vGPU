//! 长连接工作线程只持有当前队列的状态。槽位复用时重建设备，旧编号永久失效。
use super::{FrameSink, Frames, Native, OPEN, Replies, Requests, connect, read_request, u32_at};
use sha2::{Digest, Sha256};
use std::{
    error::Error,
    io::{self, Cursor, Read, Write},
    net::{Shutdown, TcpStream},
    sync::{Arc, Mutex, mpsc},
    thread,
    time::Duration,
};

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
}

struct LiveOutput<'a> {
    wire: Replies<TcpStream>,
    seed: u8,
    profile: &'a [u8],
    count: u32,
    bytes: u64,
}

impl FrameSink for LiveOutput<'_> {
    fn send(&mut self, data: &[u8]) -> io::Result<()> {
        // 应用已经从服务读过预取的能力页，每个实际设备都需与它匹配。
        match self.count {
            0 if data != [self.seed] => return Err(io::Error::other("设备种子不一致")),
            1 if data != self.profile => return Err(io::Error::other("设备能力页变化")),
            0 | 1 => (),
            _ => self.wire.send(data)?,
        }
        self.bytes += data.len() as u64;
        self.count += 1;
        Ok(())
    }
}

fn process(job: Job, first: u8, caps: &[u8], link: &Link) -> Result<(), Box<dyn Error>> {
    let token = job.token;
    let seed = seed_for(first, token);
    let mut device = Native::open(128, 96)?;
    device.set_trace_slot(token);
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
    } else {
        result?;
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
            digest: Sha256::new(),
            expanded: 0,
            bytes: 0,
        }
    }
    fn accept(&mut self, token: u32, seq: u32, packet: Vec<u8>, end: bool) -> io::Result<()> {
        if token != self.token || seq != self.next || seq == u32::MAX {
            return Err(io::Error::other("持续队列编号过期或序号不连续"));
        }
        if self.input.is_none() {
            let (tx, input) = mpsc::sync_channel(1);
            self.jobs
                .try_send(Job { token, input })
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
        self.next += 1;
        if end {
            self.input.take();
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
            self.next = 2;
            self.token = self
                .token
                .checked_add(STEP)
                .ok_or_else(|| io::Error::other("队列编号用尽"))?;
        }
        Ok(())
    }
}

fn dispatch(
    conn: &mut impl Read,
    mut lanes: Vec<Lane>,
    control: &mut impl FrameSink,
) -> io::Result<(u64, u64)> {
    let mut sessions = 0;
    let mut pings = 0;
    loop {
        let mut header = [0; 12];
        conn.read_exact(&mut header)?;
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
                _ => return Err(io::Error::other("仍有活动队列或控制请求无效")),
            }
        }
        let index = ((token - 1) % STEP) as usize;
        let lane = lanes
            .get_mut(index)
            .ok_or_else(|| io::Error::other("槽位超出范围"))?;
        let (packet, end) = read_request(conn, size)?;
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
    if &hello[..7] != b"RGFXM2\n" || u32_at(&hello[7..]) != count {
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
    let mut workers = Vec::new();
    let mut lanes = Vec::new();
    for slot in 1..=count {
        let (jobs, rx) = mpsc::sync_channel(1);
        lanes.push(Lane::new(slot, jobs));
        let stream = link.clone();
        let stop = conn.try_clone()?;
        let profile = caps.clone();
        workers.push(
            thread::Builder::new()
                .name(format!("live-{slot}"))
                .spawn(move || {
                    while let Ok(job) = rx.recv() {
                        if let Err(e) = process(job, seed, &profile, &stream) {
                            let _ = stop.shutdown(Shutdown::Both);
                            return Err(format!("队列 {slot} 处理失败 {e}"));
                        }
                    }
                    Ok(())
                })?,
        );
    }
    let result = dispatch(&mut conn, lanes, &mut control);
    let all: Vec<_> = workers.into_iter().map(|t| t.join()).collect();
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
    fn heartbeat_and_idle_stop_without_device() {
        let (jobs, rx) = mpsc::sync_channel(1);
        let mut ctrl = Vec::new();
        let bytes = [packet(0, 1, &[]), packet(0, 1, &[]), packet(0, 0, &[])].concat();
        let stats = dispatch(&mut &bytes[..], vec![Lane::new(1, jobs)], &mut ctrl).unwrap();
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
            assert!(dispatch(&mut &bytes[..], vec![Lane::new(1, jobs)], &mut Vec::new()).is_err());
        }
    }
}
