use std::{
    io::{Read, Write},
    net::{SocketAddrV4, TcpStream},
    time::{Duration, Instant},
};
#[path = "../../guest-wire/draw.rs"]
mod draw;
mod encoder;
#[path = "../../guest-wire/frames.rs"]
mod frames;
#[cfg(target_os = "macos")]
mod macos;
#[path = "../../guest-wire/packet.rs"]
mod packet;
mod texture;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    #[cfg(target_os = "macos")]
    if std::env::args_os()
        .nth(1)
        .is_none_or(|v| v.to_string_lossy().starts_with("-psn_"))
    {
        return macos::launch();
    }
    let addr = std::env::args()
        .nth(1)
        .ok_or("请指定宿主的 VMnet IPv4 地址及端口")?
        .parse::<SocketAddrV4>()?;
    let textures = texture::Stream::open(std::env::args_os().nth(2))?;
    run(addr, textures)
}

fn run(
    addr: SocketAddrV4,
    mut textures: texture::Stream,
) -> Result<(), Box<dyn std::error::Error>> {
    if !addr.ip().is_private() && !addr.ip().is_loopback() {
        return Err("测试只允许回环或私有地址".into());
    }
    let deadline = Duration::from_secs(15);
    let mut stream = TcpStream::connect_timeout(&addr.into(), deadline)?;
    stream.set_nodelay(true)?;
    stream.set_read_timeout(Some(deadline))?;
    stream.set_write_timeout(Some(deadline))?;
    stream.write_all(b"RGFX03\n")?;
    let mut seed = [0];
    stream.read_exact(&mut seed)?;
    if seed[0] == 0 {
        return Err("种子错误".into());
    }
    stream.write_all(&textures.count.to_le_bytes())?;
    for seq in 1..=4u64 + u64::from(textures.count) {
        let start = Instant::now();
        let value = seed[0].wrapping_add((seq as u8).wrapping_mul(29));
        let sample = if seq > 4 {
            let (batch, hash) = textures.batch(seq, seed[0])?;
            stream.write_all(&batch)?;
            hash
        } else if seq == 1 {
            stream.write_all(&encoder::fill(seq, value)?)?;
            [value; 8]
        } else {
            let mut batch = draw::palette(value).as_flattened().to_vec();
            batch.extend_from_slice(&encoder::paint(seq, value)?);
            stream.write_all(&batch)?;
            draw::expected(value).to_le_bytes()
        };
        let mut reply = [0u8; 80];
        stream.read_exact(&mut reply[..24])?;
        let accepted = start.elapsed();
        stream.read_exact(&mut reply[24..])?;
        if !packet::verify(seq, sample, &reply) {
            return Err("Reims 返回内容错误".into());
        }
        println!(
            "命令 {seq} 值 {value} 提交耗时 {accepted:?} 完成往返 {:?}",
            start.elapsed()
        );
        stream.write_all(&[0xac, seq as u8, value])?;
    }
    stream.write_all(b"RGFXPASS\n")?;
    println!("RGFXPASS");
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn check_each_response_field() {
        let mut r = [0u8; 80];
        for (at, tag, size) in [(0, 0x406u32, 24u32), (24, 0x400, 48)] {
            r[at..at + 4].copy_from_slice(&tag.to_le_bytes());
            r[at + 4..at + 8].copy_from_slice(&size.to_le_bytes());
            r[at + 8..at + 16].copy_from_slice(&1u64.to_le_bytes());
            r[at + 16..at + 24].copy_from_slice(&201u64.to_le_bytes());
        }
        r[72..].fill(68);
        assert!(packet::verify(1, [68; 8], &r));
        for i in (0..48).chain(64..80) {
            let mut bad = r;
            bad[i] ^= 1;
            assert!(!packet::verify(1, [68; 8], &bad));
        }
    }
}
