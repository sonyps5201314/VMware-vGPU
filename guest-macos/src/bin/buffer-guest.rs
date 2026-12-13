#[path = "../buffers.rs"]
mod buffers;
#[path = "../link.rs"]
mod link;
use buffers::Session;
type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

fn main() -> Result<()> {
    let addr = std::env::args()
        .nth(1)
        .ok_or("需要宿主地址和端口")?
        .parse()?;
    let mut conn = Session::connect(addr)?;
    let source = conn.create(65536)?;
    let mut input: Vec<u8> = (0..65536)
        .map(|x| ((x * 17 + x / 256) as u8) ^ conn.seed)
        .collect();
    conn.upload(&source, 0, &input)?;
    let mut expected = vec![0; 65536];
    let mut got = vec![0; 65536];
    for i in 0..64u32 {
        let output = conn.create(65536)?;
        let v = conn.seed.wrapping_add(i as u8);
        conn.read(&output, 0, &mut got)?;
        if got.iter().any(|&b| b != 0) {
            return Err("重新分配的缓冲区没有清空".into());
        }
        conn.fill(&output, 0, 65536, v)?;
        expected.fill(v);
        let at = 128 + 4 * (i * 97 % 2048);
        let to = 256 + 4 * (i * 89 % 2048);
        let patch = [v ^ 0xff; 53];
        conn.upload(&source, at + 3, &patch)?;
        input[at as usize + 3..at as usize + 56].copy_from_slice(&patch);
        let n = 4096 + i * 4;
        conn.copy(&source, at, &output, to, n)?;
        expected[to as usize..(to + n) as usize]
            .copy_from_slice(&input[at as usize..(at + n) as usize]);
        conn.fill(&output, to + 60, 100, v ^ 0x55)?;
        expected[to as usize + 60..to as usize + 160].fill(v ^ 0x55);
        conn.read(&output, 0, &mut got)?;
        if let Some(offset) = got.iter().zip(&expected).position(|(a, b)| a != b) {
            return Err(format!(
                "第 {i} 轮字节 {offset} 与预期不符，实际 {}，预期 {}",
                got[offset], expected[offset]
            )
            .into());
        }
        conn.release(output)?;
    }
    conn.read(&source, 0, &mut got)?;
    if got != input {
        return Err("源对象被意外覆盖".into());
    }
    conn.release(source)?;
    conn.finish()?;
    addr.log(format_args!(
        "RGFXPASS 64 次目标分配与复用，192 条 GPU 操作和 129 次完整回读一致"
    ));
    Ok(())
}
