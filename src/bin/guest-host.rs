use std::{
    fs::OpenOptions,
    io, thread,
    time::{Duration, Instant},
};
use vmware_vgpu::native::Native;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let mut args = std::env::args().skip(1);
    let seed = args.next().ok_or("需要种子")?.parse::<u8>()?;
    let mut device = Native::open(128, 96)?;
    match args.next().as_deref() {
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
        _ => Err("需要选择 --vmware 或 --stdio".into()),
    }
}
