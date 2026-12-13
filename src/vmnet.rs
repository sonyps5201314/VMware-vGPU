//! Windows 主动接入测试应用。只传输 RGFX07，验收用的字节流在会话结束后交给父进程。
use std::{
    error::Error,
    io::{self, Read, Write},
    net::{IpAddr, Ipv4Addr, SocketAddrV4, TcpStream},
    time::Duration,
};
use vmware_vgpu::native::Native;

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

pub fn run(
    device: &mut Native,
    seed: u8,
    mut args: impl Iterator<Item = String>,
) -> Result<(), Box<dyn Error>> {
    let local: Ipv4Addr = args.next().ok_or("缺少 VMnet 本机地址")?.parse()?;
    let guest: SocketAddrV4 = args.next().ok_or("缺少客体应用地址")?.parse()?;
    if args.next().is_some() || !permitted(local, guest) {
        return Err("VMnet 队列要求指定私有本机和另一台客体的应用端口".into());
    }
    let mut conn = TcpStream::connect_timeout(&guest.into(), Duration::from_secs(6))?;
    if conn.local_addr()?.ip() != IpAddr::V4(local) || conn.peer_addr()? != guest.into() {
        return Err("连接端点与测试机的 VMnet 地址不符".into());
    }
    conn.set_nodelay(true)?;
    conn.set_read_timeout(Some(Duration::from_secs(15)))?;
    conn.set_write_timeout(Some(Duration::from_secs(15)))?;
    let mut hello = [0u8; 7];
    conn.read_exact(&mut hello)?;
    if &hello != b"RGFX07\n" {
        return Err("客体未发出原生 Metal 队列握手".into());
    }
    eprintln!("VMNET_QUEUE local={local} peer={guest}");
    let mut input = Record::new(hello.as_slice().chain(conn.try_clone()?));
    let mut output = Record::new(conn);
    device.serve_probe(&mut input, &mut output, seed)?;
    output.flush()?;
    output.stream.shutdown(std::net::Shutdown::Write)?;
    let mut out = io::stdout().lock();
    for record in [&input.bytes, &output.bytes] {
        out.write_all(&(record.len() as u64).to_le_bytes())?;
        out.write_all(record)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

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
