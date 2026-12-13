use std::{
    io::{Read, Write},
    time::Instant,
};
#[cfg(any(test, target_os = "macos"))]
mod device;
#[path = "../../guest-wire/draw.rs"]
mod draw;
mod encoder;
#[path = "../../guest-wire/frames.rs"]
mod frames;
mod link;
#[cfg(target_os = "macos")]
mod macos;
#[cfg(target_os = "macos")]
mod mapped;
#[cfg(target_os = "macos")]
#[path = "metal/service.rs"]
mod metal;
#[cfg(target_os = "macos")]
#[path = "../../guest-wire/metal.rs"]
mod metal_wire;
#[path = "../../guest-wire/packet.rs"]
mod packet;
#[path = "../../guest-wire/region.rs"]
mod region;
mod surface;
mod texture;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    #[cfg(target_os = "macos")]
    if std::env::args_os().nth(1).as_deref() == Some(std::ffi::OsStr::new("--session-check")) {
        return macos::session_check();
    }
    #[cfg(target_os = "macos")]
    if std::env::args_os().nth(1).as_deref() == Some(std::ffi::OsStr::new("--metal-status")) {
        println!("{}", macos::metal()?);
        return Ok(());
    }
    #[cfg(target_os = "macos")]
    if std::env::args_os()
        .nth(1)
        .is_none_or(|v| v.to_string_lossy().starts_with("-psn_"))
    {
        return macos::launch();
    }
    let target = std::env::args()
        .nth(1)
        .ok_or("请指定宿主的 VMnet IPv4 地址及端口")?;
    #[cfg(target_os = "macos")]
    if matches!(target.as_str(), "--mapped" | "--metal-queue") {
        return Ok(mapped::serve(target == "--metal-queue")?);
    }
    let mut args = std::env::args_os().skip(2);
    let source = args.next();
    if source.as_deref() == Some(std::ffi::OsStr::new("--capture")) {
        let dir = std::path::PathBuf::from(args.next().ok_or("缺少回传目录")?);
        let textures = texture::Stream::open(args.next())?;
        std::fs::create_dir(&dir)?;
        let mut gallery = Vec::new();
        let mut capture = |seq, pixels: &[u8]| {
            std::fs::File::create_new(dir.join(format!("frame-{seq}.bgra")))?.write_all(pixels)?;
            if seq <= 7 {
                gallery.push(pixels.to_vec());
            }
            Ok(())
        };
        match target.as_str() {
            #[cfg(target_os = "macos")]
            "--mapped-client" => drive(
                link::Endpoint::Stdio,
                mapped::Client::inherit()?,
                textures,
                Some(&mut capture),
            )?,
            _ => run(target.parse()?, textures, Some(&mut capture))?,
        }
        if gallery.len() == 6 {
            std::fs::File::create_new(dir.join("display.bmp"))?
                .write_all(&surface::sheet(&gallery)?)?;
        }
        Ok(())
    } else {
        run(target.parse()?, texture::Stream::open(source)?, None)
    }
}

type Present<'a> = dyn FnMut(u64, &[u8]) -> std::io::Result<()> + 'a;

struct Submission {
    upload: Vec<u8>,
    command: Vec<u8>,
    sample: [u8; 8],
}

trait Channel {
    type Control: Read + Write;
    fn control(&mut self) -> &mut Self::Control;
    fn submit(&mut self, msg: Submission) -> std::io::Result<()>;
    fn submitted(&mut self, _seq: u64, out: &mut [u8]) -> std::io::Result<()> {
        self.control().read_exact(out)
    }
    fn completed(&mut self, _seq: u64, out: &mut [u8]) -> std::io::Result<()> {
        self.control().read_exact(out)
    }
    fn pixels<'a>(
        &mut self,
        surface: &'a mut surface::Surface,
        hash: u64,
    ) -> std::io::Result<(&'a [u8], usize)> {
        surface.read(self.control(), hash)
    }
}

impl Channel for link::Link {
    type Control = Self;
    fn control(&mut self) -> &mut Self {
        self
    }
    fn submit(&mut self, mut msg: Submission) -> std::io::Result<()> {
        msg.upload.extend_from_slice(&msg.command);
        self.write_all(&msg.upload)
    }
}

fn run(
    addr: link::Endpoint,
    textures: texture::Stream,
    present: Option<&mut Present<'_>>,
) -> Result<(), Box<dyn std::error::Error>> {
    drive(addr, addr.connect()?, textures, present)
}

fn drive(
    addr: link::Endpoint,
    mut stream: impl Channel,
    mut textures: texture::Stream,
    mut present: Option<&mut Present<'_>>,
) -> Result<(), Box<dyn std::error::Error>> {
    let mut screen = surface::Surface::default();
    stream.control().write_all(if present.is_some() {
        b"RGFX06\n"
    } else {
        b"RGFX03\n"
    })?;
    let mut seed = [0];
    stream.control().read_exact(&mut seed)?;
    if seed[0] == 0 {
        return Err("种子错误".into());
    }
    stream.control().write_all(&textures.count.to_le_bytes())?;
    for seq in 1..=4u64 + u64::from(textures.count) {
        let start = Instant::now();
        let value = seed[0].wrapping_add((seq as u8).wrapping_mul(29));
        let msg = if seq > 4 {
            textures.batch(seq, seed[0])?
        } else if seq == 1 {
            Submission {
                upload: Vec::new(),
                command: encoder::fill(seq, value)?,
                sample: [value; 8],
            }
        } else {
            Submission {
                upload: draw::palette(value).as_flattened().to_vec(),
                command: encoder::paint(seq, value)?,
                sample: draw::expected(value).to_le_bytes(),
            }
        };
        let sample = msg.sample;
        stream.submit(msg)?;
        let mut reply = [0u8; 80];
        stream.submitted(seq, &mut reply[..24])?;
        let accepted = start.elapsed();
        stream.completed(seq, &mut reply[24..])?;
        if !packet::verify(seq, sample, &reply) {
            return Err("Reims 返回内容错误".into());
        }
        if let Some(accept) = present.as_mut()
            && seq > 1
        {
            let (pixels, n) = stream.pixels(&mut screen, u64::from_le_bytes(sample))?;
            accept(seq, pixels)?;
            addr.log(format_args!("DISPLAY {seq} 收到 {n} 字节像素"));
        }
        addr.log(format_args!(
            "命令 {seq} 值 {value} 提交耗时 {accepted:?} 完成往返 {:?}",
            start.elapsed()
        ));
        stream.control().write_all(&[0xac, seq as u8, value])?;
        if present.is_some() && seq > 1 {
            stream
                .control()
                .write_all(&screen.checksum().to_le_bytes())?;
        }
    }
    stream.control().write_all(b"RGFXPASS\n")?;
    addr.log(format_args!("RGFXPASS"));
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
