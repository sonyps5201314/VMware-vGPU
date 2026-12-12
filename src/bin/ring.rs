use vmware_vgpu::native::Native;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let mut dev = Native::open(128, 96)?;
    dev.check_queues()?;
    let mut frame = [19, 71, 97, 255].repeat(128 * 96);
    for i in 0..1024 {
        let j = i * 4;
        frame[j..j + 4].copy_from_slice(&[i as u8, (i >> 8) as u8, 120, 255]);
        let out = dev.scanout(&frame)?;
        if let Some(x) = frame.iter().zip(&out).position(|(a, b)| a != b) {
            return Err(format!("帧 {i} 字节 {x} 预期 {} 实际 {}", frame[x], out[x]).into());
        }
    }
    println!("Reims 控制环 1024 帧全部匹配");
    Ok(())
}
