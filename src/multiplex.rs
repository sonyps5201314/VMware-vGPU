//! 一条 VMnet 连接上的独立图形上下文。每个设备仅由创建它的线程操作。
use super::{FrameSink, Frames, Native, Record, connect, record_session};
use std::{
    error::Error,
    io::{self, Cursor, Read, Write},
    net::{Shutdown, TcpStream},
    sync::{Arc, Mutex, mpsc},
    thread,
    time::Duration,
};

const MAX_PACKET: usize = 65536 + 20;
#[path = "live.rs"]
pub mod live;
const OPEN: &[u8] = b"RGFX07\n\x07\0\0\0\0\0\0\0";

struct Requests {
    current: Cursor<Vec<u8>>,
    packets: mpsc::Receiver<Vec<u8>>,
    cancelled: bool,
    live: bool,
}

impl Read for Requests {
    fn read(&mut self, data: &mut [u8]) -> io::Result<usize> {
        if data.is_empty() {
            return Ok(0);
        }
        if self.current.position() == self.current.get_ref().len() as u64 {
            // 接收端关闭时不能把上一条已完成的请求误报为当前失败的命令。
            self.current = Cursor::default();
            self.current = Cursor::new(if self.live {
                self.packets.recv().map_err(io::Error::other)?
            } else {
                self.packets
                    .recv_timeout(Duration::from_secs(90))
                    .map_err(io::Error::other)?
            });
            if self.current.get_ref().is_empty() {
                self.cancelled = true;
                return Err(io::Error::from(io::ErrorKind::ConnectionAborted));
            }
        }
        self.current.read(data)
    }
}

struct Replies<T> {
    stream: Arc<Mutex<T>>,
    slot: u32,
    seq: u32,
}

impl<T: Write> FrameSink for Replies<T> {
    fn send(&mut self, data: &[u8]) -> io::Result<()> {
        let mut conn = self
            .stream
            .lock()
            .map_err(|_| io::Error::other("应答流已关闭"))?;
        let mut header = [0u8; 12];
        header[..4].copy_from_slice(&self.slot.to_le_bytes());
        header[4..8].copy_from_slice(&self.seq.to_le_bytes());
        header[8..].copy_from_slice(&(data.len() as u32).to_le_bytes());
        conn.write_all(&header)?;
        conn.write_all(data)?;
        conn.flush()?;
        self.seq += 1;
        Ok(())
    }
}

struct Capture {
    input: Vec<u8>,
    output: Vec<u8>,
    count: u32,
    cancelled: bool,
}

fn serve(
    slot: u32,
    seed: u8,
    stream: Arc<Mutex<TcpStream>>,
    packets: mpsc::Receiver<Vec<u8>>,
) -> Result<Capture, Box<dyn Error>> {
    let mut device = Native::open(128, 96)?;
    device.set_trace_slot(slot);
    eprintln!(
        "MUX_WORKER slot={slot} seed={seed} thread={:?}",
        thread::current().id()
    );
    let mut input = Record::new(Requests {
        current: Cursor::new(OPEN.to_vec()),
        packets,
        cancelled: false,
        live: false,
    });
    let mut output = Record::new(Frames {
        link: Replies {
            stream,
            slot,
            seq: 0,
        },
        pending: Vec::new(),
        count: 0,
    });
    let result = device.serve_probe(&mut input, &mut output, seed);
    let cancelled = input.stream.cancelled;
    if cancelled {
        if result.is_ok() || !output.stream.pending.is_empty() {
            return Err("取消的队列仍有未发送的应答".into());
        }
        // 等本线程的设备和对象表回收后，才确认应用提前退出。
        drop(device);
        output.stream.link.send(&[])?;
    } else {
        result?;
        output.flush()?;
        if !output.bytes.ends_with(b"RGFXPASS\n") {
            return Err("并行绘图没有收到结束回执".into());
        }
    }
    Ok(Capture {
        input: input.bytes,
        output: output.bytes,
        count: output.stream.link.seq,
        cancelled,
    })
}

struct Lane {
    sender: mpsc::SyncSender<Vec<u8>>,
    next: u32,
    closed: bool,
}

fn u32_at(bytes: &[u8]) -> u32 {
    u32::from_le_bytes(bytes[..4].try_into().unwrap())
}

fn read_request(conn: &mut impl Read, size: usize, live: bool) -> io::Result<(Vec<u8>, bool)> {
    if size == 0 {
        return Ok((Vec::new(), true));
    }
    if !(8..=MAX_PACKET).contains(&size) {
        return Err(io::Error::other("并行请求长度错误"));
    }
    let mut body = vec![0; size];
    conn.read_exact(&mut body)?;
    let op = u32_at(&body);
    if !(matches!(op, 1..=6 | 8)
        || (live && op == 9 && size == 24)
        || (live && op == 11 && (24..=65552).contains(&size) && size.is_multiple_of(8))
        || (live
            && op == 12
            && (size == 88 || ((120..=16472).contains(&size) && (size - 88).is_multiple_of(16))))
        || (live && op == 10 && (88..=4104).contains(&size) && size.is_multiple_of(8)))
        || u32_at(&body[4..]) as usize != size - 8
        || (op == 6 && size != 8)
    {
        return Err(io::Error::other("并行队列请求头异常"));
    }
    Ok((body, op == 6))
}

fn dispatch(conn: &mut impl Read, lanes: &mut [Lane]) -> io::Result<()> {
    let mut left = lanes.len();
    while left > 0 {
        let mut header = [0; 12];
        conn.read_exact(&mut header)?;
        let slot = u32_at(&header) as usize;
        let seq = u32_at(&header[4..]);
        let size = u32_at(&header[8..]) as usize;
        if slot == 0 || slot > lanes.len() || (size != 0 && !(8..=MAX_PACKET).contains(&size)) {
            return Err(io::Error::other("并行队列的编号或数据长度不合法"));
        }
        let lane = &mut lanes[slot - 1];
        if lane.closed || lane.next != seq || seq >= 8193 {
            return Err(io::Error::other("并行队列序号错误或已经关闭"));
        }
        let (body, ending) = read_request(conn, size, false)?;
        lane.sender.try_send(body).map_err(io::Error::other)?;
        lane.next += 1;
        if ending {
            lane.closed = true;
            left -= 1;
        }
    }
    Ok(())
}

pub fn run(seed: u8, mut args: impl Iterator<Item = String>) -> Result<(), Box<dyn Error>> {
    let count = args.next().ok_or("缺少并行队列数")?.parse::<u32>()?;
    if !(2..=4).contains(&count) || seed == 0 || seed as u32 + 17 * (count - 1) > 127 {
        return Err("并行队列数或首个种子不合法".into());
    }
    let mut conn = connect(args)?;
    let mut hello = [0; 11];
    conn.read_exact(&mut hello)?;
    if &hello[..7] != b"RGFXM1\n" || u32_at(&hello[7..]) != count {
        return Err("并行图形服务握手不匹配".into());
    }
    conn.set_read_timeout(Some(Duration::from_secs(90)))?;
    let stream = Arc::new(Mutex::new(conn.try_clone()?));
    let mut lanes = Vec::new();
    let mut workers = Vec::new();
    for slot in 1..=count {
        let (sender, receiver) = mpsc::sync_channel(1);
        lanes.push(Lane {
            sender,
            next: 2,
            closed: false,
        });
        let stream = stream.clone();
        let stop = conn.try_clone()?;
        let current = seed + 17 * (slot - 1) as u8;
        workers.push(
            thread::Builder::new()
                .name(format!("rgfx-{slot}"))
                .spawn(move || {
                    serve(slot, current, stream, receiver).map_err(|err| {
                        let _ = stop.shutdown(Shutdown::Both);
                        format!("队列 {slot} 失败 {err}")
                    })
                })?,
        );
    }
    let input = dispatch(&mut conn, &mut lanes);
    let expected: Vec<_> = lanes.iter().map(|lane| lane.next).collect();
    drop(lanes);
    let mut outputs = Vec::new();
    for worker in workers {
        outputs.push(worker.join().map_err(|_| "并行图形线程异常退出"));
    }
    for (i, result) in outputs.into_iter().enumerate() {
        let result = result??;
        if result.count != expected[i] {
            return Err("请求与应答数量不同".into());
        }
        eprintln!(
            "{} slot={} frames={} up={} down={}",
            if result.cancelled {
                "MUX_CANCEL"
            } else {
                "MUX_DONE"
            },
            i + 1,
            result.count,
            result.input.len(),
            result.output.len()
        );
        record_session(&result.input, &result.output)?;
    }
    input?;
    conn.shutdown(Shutdown::Write)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packet(slot: u32, seq: u32, body: &[u8]) -> Vec<u8> {
        [
            slot.to_le_bytes().as_slice(),
            &seq.to_le_bytes(),
            &(body.len() as u32).to_le_bytes(),
            body,
        ]
        .concat()
    }

    fn lane() -> (Lane, mpsc::Receiver<Vec<u8>>) {
        let (sender, receiver) = mpsc::sync_channel(3);
        (
            Lane {
                sender,
                next: 2,
                closed: false,
            },
            receiver,
        )
    }

    const END: &[u8] = b"\x06\0\0\0\0\0\0\0";

    #[test]
    fn interleave_cancel_and_finish() {
        let (first, a) = lane();
        let (second, b) = lane();
        let mut lanes = [first, second];
        let work = b"\x02\0\0\0\x08\0\0\0abcdefgh";
        let stream = [packet(2, 2, work), packet(1, 2, &[]), packet(2, 3, END)].concat();
        dispatch(&mut &stream[..], &mut lanes).unwrap();
        assert_eq!(lanes[0].next, 3);
        assert_eq!(lanes[1].next, 4);
        let mut input = Requests {
            current: Cursor::new(Vec::new()),
            packets: a,
            cancelled: false,
            live: false,
        };
        assert_eq!(
            input.read(&mut [0; 1]).unwrap_err().kind(),
            io::ErrorKind::ConnectionAborted
        );
        assert!(input.cancelled);
        assert_eq!(b.try_recv().unwrap(), work);
        assert_eq!(b.try_recv().unwrap(), END);
    }

    #[test]
    fn reject_bad_slot_sequence_and_packet_before_delivery() {
        let mut long = packet(1, 2, END);
        long[8..12].copy_from_slice(&((MAX_PACKET + 1) as u32).to_le_bytes());
        for stream in [
            packet(0, 2, END),
            packet(3, 2, END),
            packet(1, 1, END),
            packet(1, 3, END),
            packet(1, 2, b"1234"),
            packet(1, 2, b"\x06\0\0\0\x01\0\0\0"),
            packet(1, 2, b"\x07\0\0\0\0\0\0\0"),
            long,
        ] {
            let (first, a) = lane();
            let (second, b) = lane();
            assert!(dispatch(&mut &stream[..], &mut [first, second]).is_err());
            assert!(a.try_recv().is_err() && b.try_recv().is_err());
        }
    }

    #[test]
    fn closed_slot_cannot_reopen_in_same_group() {
        let (first, a) = lane();
        let (second, _b) = lane();
        let stream = [packet(1, 2, END), packet(1, 3, END), packet(2, 2, END)].concat();
        assert!(dispatch(&mut &stream[..], &mut [first, second]).is_err());
        assert_eq!(a.try_recv().unwrap(), END);
        assert!(a.try_recv().is_err());
    }

    #[test]
    fn independent_sequence_and_header_on_shared_writer() {
        let stream = Arc::new(Mutex::new(Vec::<u8>::new()));
        let mut a = Replies {
            stream: stream.clone(),
            slot: 1,
            seq: 0,
        };
        let mut b = Replies {
            stream: stream.clone(),
            slot: 2,
            seq: 0,
        };
        b.send(b"abcdef").unwrap();
        a.send(b"x").unwrap();
        b.send(&[]).unwrap();
        assert_eq!(
            *stream.lock().unwrap(),
            [
                packet(2, 0, b"abcdef"),
                packet(1, 0, b"x"),
                packet(2, 1, &[])
            ]
            .concat()
        );
    }
}
