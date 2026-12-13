use std::{
    io::{self, Read, Write},
    net::{SocketAddrV4, TcpStream},
    str::FromStr,
    time::Duration,
};

#[derive(Clone, Copy)]
pub enum Endpoint {
    Tcp(SocketAddrV4),
    Stdio,
}

impl FromStr for Endpoint {
    type Err = std::net::AddrParseError;
    fn from_str(text: &str) -> Result<Self, Self::Err> {
        match text {
            "--stdio" => Ok(Self::Stdio),
            _ => Ok(Self::Tcp(text.parse()?)),
        }
    }
}

impl Endpoint {
    pub fn connect(self) -> io::Result<Link> {
        match self {
            Self::Stdio => Ok(Link::Stdio),
            Self::Tcp(addr) => {
                if !addr.ip().is_private() && !addr.ip().is_loopback() {
                    return Err(io::Error::other("仅允许回环地址或测试网私有地址"));
                }
                let timeout = Duration::from_secs(15);
                let stream = TcpStream::connect_timeout(&addr.into(), timeout)?;
                stream.set_nodelay(true)?;
                stream.set_read_timeout(Some(timeout))?;
                stream.set_write_timeout(Some(timeout))?;
                Ok(Link::Tcp(stream))
            }
        }
    }

    pub fn log(self, msg: std::fmt::Arguments<'_>) {
        match self {
            Self::Tcp(_) => println!("{msg}"),
            Self::Stdio => eprintln!("{msg}"),
        }
    }
}

pub enum Link {
    Stdio,
    Tcp(TcpStream),
}

impl Read for Link {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        match self {
            Self::Stdio => io::stdin().lock().read(buf),
            Self::Tcp(stream) => stream.read(buf),
        }
    }
}
impl Write for Link {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        match self {
            Self::Stdio => {
                // 无终端的 SSH 通道必须立刻发送二进制数据，不能依赖行缓冲。
                let mut stream = io::stdout().lock();
                stream.write_all(buf)?;
                stream.flush()?;
                Ok(buf.len())
            }
            Self::Tcp(stream) => stream.write(buf),
        }
    }
    fn flush(&mut self) -> io::Result<()> {
        match self {
            Self::Stdio => io::stdout().lock().flush(),
            Self::Tcp(stream) => stream.flush(),
        }
    }
}
