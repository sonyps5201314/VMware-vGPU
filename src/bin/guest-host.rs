use std::{
    fs::OpenOptions,
    io, thread,
    time::{Duration, Instant},
};
use vmware_vgpu::native::Native;

#[path = "../vmnet.rs"]
mod vmnet;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let mut args = std::env::args().skip(1);
    let seed = args.next().ok_or("需要种子")?.parse::<u8>()?;
    let mode = args.next();
    if mode.as_deref() == Some("--vmnet-live") {
        return vmnet::multiplex::live::run(seed, args);
    }
    if mode.as_deref() == Some("--vmnet-mux") {
        return vmnet::multiplex::run(seed, args);
    }
    if mode.as_deref() == Some("--vmnet-provider") {
        return vmnet::provider(seed, args);
    }
    let mut device = Native::open(128, 96)?;
    match mode.as_deref() {
        Some("--vmnet-queue") => vmnet::run(&mut device, seed, args),
        Some("--listen") => {
            let addr = args
                .next()
                .ok_or("需要指定宿主 VMnet 的 IPv4 地址和端口")?
                .parse::<std::net::SocketAddrV4>()?;
            if !addr.ip().is_private() && !addr.ip().is_loopback() {
                return Err("只允许指定私有接口或回环地址".into());
            }
            let allowed = match args.next().as_deref() {
                None => None,
                Some("--peer") => {
                    let ip = args
                        .next()
                        .ok_or("缺少客体地址")?
                        .parse::<std::net::Ipv4Addr>()?;
                    if args.next().is_some()
                        || !(ip.is_private() && addr.ip().is_private()
                            || ip.is_loopback() && addr.ip().is_loopback())
                    {
                        return Err("请使用同类型的私有地址或回环地址".into());
                    }
                    Some(std::net::IpAddr::V4(ip))
                }
                _ => return Err("可选参数为 --peer 客体IPv4".into()),
            };
            let listener = std::net::TcpListener::bind(addr)?;
            println!("LISTEN {}", listener.local_addr()?);
            listener.set_nonblocking(true)?;
            let deadline = Instant::now() + Duration::from_secs(90);
            let (mut input, peer) = loop {
                if Instant::now() >= deadline {
                    return Err("等待指定客体连接超时".into());
                }
                match listener.accept() {
                    Ok((_, peer)) if allowed.is_some_and(|ip| peer.ip() != ip) => continue,
                    Ok(pair) => break pair,
                    Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                        thread::sleep(Duration::from_millis(20))
                    }
                    Err(e) => return Err(e.into()),
                }
            };
            drop(listener);
            eprintln!("接入 {peer}");
            input.set_nonblocking(false)?;
            input.set_nodelay(true)?;
            input.set_read_timeout(Some(Duration::from_secs(15)))?;
            input.set_write_timeout(Some(Duration::from_secs(15)))?;
            let mut output = input.try_clone()?;
            device.serve_probe(&mut input, &mut output, seed)
        }
        Some("--vmware") => {
            let deadline = Instant::now() + Duration::from_secs(45);
            let mut pipe = loop {
                let file = OpenOptions::new()
                    .read(true)
                    .write(true)
                    .open(r"\\.\pipe\vmware-vgpu-wire-probe");
                match file {
                    Ok(f) => break f,
                    Err(e)
                        if matches!(e.raw_os_error(), Some(2 | 231))
                            && Instant::now() < deadline =>
                    {
                        thread::sleep(Duration::from_millis(100))
                    }
                    Err(e) => return Err(e.into()),
                }
            };
            let mut writer = pipe.try_clone()?;
            device.serve_probe(&mut pipe, &mut writer, seed)
        }
        Some("--stdio") => {
            device.serve_probe(&mut io::stdin().lock(), &mut io::stdout().lock(), seed)
        }
        _ => Err("需要选择 --vmware、--listen 或 --stdio".into()),
    }
}
