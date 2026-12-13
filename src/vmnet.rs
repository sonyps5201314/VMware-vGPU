//! Windows 主动接入测试应用。只传输 RGFX07，验收用的字节流在会话结束后交给父进程。
use std::{
    error::Error,
    io::{self, Read, Write},
    net::{IpAddr, Ipv4Addr, SocketAddrV4, TcpStream},
    time::Duration,
};
use vmware_vgpu::native::Native;
#[path = "multiplex.rs"]
pub mod multiplex;

const LIMIT: usize = 32 * 1024 * 1024;

struct Record<T> {
    stream: T,
    bytes: Vec<u8>,
}

impl<T> Record<T> {
    fn new(stream: T) -> Self {
        Self {
            stream,
            bytes: Vec::new(),
        }
    }

    fn append(&mut self, part: &[u8]) -> io::Result<()> {
        if part.len() > LIMIT - self.bytes.len() {
            return Err(io::Error::other("验收数据超出单向 32 MiB 上限"));
        }
        self.bytes.extend_from_slice(part);
        Ok(())
    }
}

impl<T: Read> Read for Record<T> {
    fn read(&mut self, data: &mut [u8]) -> io::Result<usize> {
        let n = self.stream.read(data)?;
        self.append(&data[..n])?;
        Ok(n)
    }
}

impl<T: Write> Write for Record<T> {
    fn write(&mut self, data: &[u8]) -> io::Result<usize> {
        let n = self.stream.write(data)?;
        self.append(&data[..n])?;
        Ok(n)
    }

    fn flush(&mut self) -> io::Result<()> {
        self.stream.flush()
    }
}

fn permitted(local: Ipv4Addr, guest: SocketAddrV4) -> bool {
    let peer = guest.ip();
    guest.port() >= 1024
        && *peer != local
        && ((local.is_private() && peer.is_private())
            || (local.is_loopback() && peer.is_loopback()))
}

fn connect(mut args: impl Iterator<Item = String>) -> Result<TcpStream, Box<dyn Error>> {
    let local: Ipv4Addr = args.next().ok_or("缺少 VMnet 本机地址")?.parse()?;
    let guest: SocketAddrV4 = args.next().ok_or("缺少客体应用地址")?.parse()?;
    if args.next().is_some() || !permitted(local, guest) {
        return Err("VMnet 队列要求指定私有本机和另一台客体的应用端口".into());
    }
    let conn = TcpStream::connect_timeout(&guest.into(), Duration::from_secs(6))?;
    if conn.local_addr()?.ip() != IpAddr::V4(local) || conn.peer_addr()? != guest.into() {
        return Err("连接端点与测试机的 VMnet 地址不符".into());
    }
    conn.set_nodelay(true)?;
    conn.set_read_timeout(Some(Duration::from_secs(15)))?;
    conn.set_write_timeout(Some(Duration::from_secs(15)))?;
    eprintln!("VMNET_QUEUE local={local} peer={guest}");
    Ok(conn)
}

fn begin(conn: &mut TcpStream) -> io::Result<[u8; 7]> {
    let mut hello = [0u8; 7];
    conn.read_exact(&mut hello)?;
    if &hello != b"RGFX07\n" {
        return Err(io::Error::other("客体未发出原生 Metal 队列握手"));
    }
    Ok(hello)
}

fn record_session(input: &[u8], output: &[u8]) -> io::Result<()> {
    let mut out = io::stdout().lock();
    for record in [input, output] {
        out.write_all(&(record.len() as u64).to_le_bytes())?;
        out.write_all(record)?;
    }
    out.flush()
}

pub fn run(
    device: &mut Native,
    seed: u8,
    args: impl Iterator<Item = String>,
) -> Result<(), Box<dyn Error>> {
    let mut conn = connect(args)?;
    let hello = begin(&mut conn)?;
    let mut input = Record::new(hello.as_slice().chain(conn.try_clone()?));
    let mut output = Record::new(conn);
    device.serve_probe(&mut input, &mut output, seed)?;
    output.flush()?;
    output.stream.shutdown(std::net::Shutdown::Write)?;
    record_session(&input.bytes, &output.bytes)?;
    Ok(())
}

// RGFX07 在一次请求的完整应答写完时 flush。服务层增加长度，应用端仍接收原始字节。
struct Frames<T> {
    link: T,
    pending: Vec<u8>,
    count: u64,
}

trait FrameSink {
    fn send(&mut self, data: &[u8]) -> io::Result<()>;
}

impl<T: Write> FrameSink for T {
    fn send(&mut self, data: &[u8]) -> io::Result<()> {
        self.write_all(&(data.len() as u32).to_le_bytes())?;
        self.write_all(data)?;
        self.flush()
    }
}

impl<T: FrameSink> Write for Frames<T> {
    fn write(&mut self, data: &[u8]) -> io::Result<usize> {
        if data.len() > 8 * (65536 + 49) - self.pending.len() {
            return Err(io::Error::other("图形服务应答超限"));
        }
        self.pending.extend_from_slice(data);
        Ok(data.len())
    }

    fn flush(&mut self) -> io::Result<()> {
        if !self.pending.is_empty() {
            self.link.send(&self.pending)?;
            self.pending.clear();
            self.count += 1;
        }
        Ok(())
    }
}

pub fn provider(seed: u8, mut args: impl Iterator<Item = String>) -> Result<(), Box<dyn Error>> {
    let count = args
        .next()
        .ok_or("缺少设备服务的验收次数")?
        .parse::<u32>()?;
    if !(1..=16).contains(&count) || !(1..=127).contains(&seed) {
        return Err("设备服务参数无效".into());
    }
    let mut conn = connect(args)?;
    conn.set_read_timeout(Some(Duration::from_secs(90)))?;
    for i in 1..=count {
        let hello = begin(&mut conn)?;
        eprintln!("PROVIDER_BEGIN index={i}");
        let mut device = Native::open(128, 96)?;
        let mut input = Record::new(hello.as_slice().chain(conn.try_clone()?));
        let mut output = Record::new(Frames {
            link: &mut conn,
            pending: Vec::new(),
            count: 0,
        });
        device.serve_probe(&mut input, &mut output, seed)?;
        output.flush()?;
        if !output.bytes.ends_with(b"RGFXPASS\n") {
            return Err("设备会话没有正常结束".into());
        }
        record_session(&input.bytes, &output.bytes)?;
        eprintln!(
            "PROVIDER_END index={i} frames={} up={} down={}",
            output.stream.count,
            input.bytes.len(),
            output.bytes.len()
        );
    }
    conn.shutdown(std::net::Shutdown::Write)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_at_flush_and_keep_plain_capture() {
        let mut out = Record::new(Frames {
            link: Vec::<u8>::new(),
            pending: Vec::new(),
            count: 0,
        });
        out.write_all(b"ab").unwrap();
        out.write_all(b"c").unwrap();
        assert!(out.stream.link.is_empty());
        out.flush().unwrap();
        out.flush().unwrap();
        out.write_all(b"xy").unwrap();
        out.flush().unwrap();
        assert_eq!(out.stream.link, b"\x03\0\0\0abc\x02\0\0\0xy");
        assert_eq!(out.bytes, b"abcxy");
        assert_eq!(out.stream.count, 2);
    }

    #[test]
    fn reject_oversized_frame_before_transmission() {
        let mut out = Frames {
            link: Vec::<u8>::new(),
            pending: Vec::new(),
            count: 0,
        };
        out.write_all(&vec![0; 8 * (65536 + 49)]).unwrap();
        assert!(out.write_all(&[1]).is_err());
        assert!(out.link.is_empty());
        assert_eq!(out.count, 0);
    }

    #[test]
    fn restrict_endpoints_and_record_only_transferred_bytes() {
        let local = Ipv4Addr::new(192, 168, 31, 1);
        let mut peer = SocketAddrV4::new(Ipv4Addr::new(192, 168, 31, 139), 43187);
        assert!(permitted(local, peer));
        assert!(!permitted(*peer.ip(), peer));
        assert!(!permitted(Ipv4Addr::LOCALHOST, peer));
        peer.set_port(1023);
        assert!(!permitted(local, peer));
        peer.set_port(55000);
        peer.set_ip(Ipv4Addr::new(203, 0, 113, 20));
        assert!(!permitted(local, peer));
        let mut output = [0u8; 3];
        let mut writer = Record::new(&mut output[..]);
        assert_eq!(writer.write(b"abcdef").unwrap(), 3);
        assert_eq!(writer.bytes, b"abc");
        let mut reader = Record::new(&output[..]);
        let mut buf = [0u8; 9];
        assert_eq!(reader.read(&mut buf).unwrap(), 3);
        assert_eq!(reader.bytes, b"abc");
    }
}
