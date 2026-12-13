use std::{
    io::{Read, Write},
    net::{SocketAddrV4, TcpStream},
    time::{Duration, Instant},
};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

unsafe extern "C" {
    fn vgpu_queue_fill(round: u64, lane: u32, value: u8, out: *mut u8, capacity: u32) -> u32;
}

fn value(seed: u8, round: u32, lane: u8) -> u8 {
    seed.wrapping_add(((2 * round + u32::from(lane)) as u8).wrapping_mul(29))
}

fn encode(round: u32, lane: u8, byte: u8) -> Result<[u8; 104]> {
    let mut data = [0u8; 896];
    // 编码器在返回前把唯一的命令缓冲复制到 data。
    let n = unsafe {
        vgpu_queue_fill(
            round.into(),
            lane.into(),
            byte,
            data.as_mut_ptr(),
            data.len() as u32,
        )
    };
    if n != 104 {
        return Err("填充命令编码失败".into());
    }
    Ok(data[..104].try_into()?)
}

fn receive(stream: &mut impl Read, width: u8, round: u32, seed: u8) -> Result<[u64; 2]> {
    let mut phases = [0u8; 2];
    let mut times = [0u64; 2];
    for _ in 0..width * 2 {
        let mut prefix = [0; 2];
        stream.read_exact(&mut prefix)?;
        let [lane, event] = prefix;
        let i = usize::from(lane);
        if lane >= width || !matches!(event, 1 | 2) || phases[i] + 1 != event {
            return Err("队列号、事件顺序或次数不符".into());
        }
        let (tag, bytes) = if event == 1 {
            (0x406u32, 24usize)
        } else {
            (0x400, 48)
        };
        let mut msg = [0u8; 56];
        stream.read_exact(&mut msg[..bytes])?;
        let obj = 200 + u64::from(round) * 2 + u64::from(lane);
        if msg[..4] != tag.to_le_bytes()
            || msg[4..8] != (bytes as u32).to_le_bytes()
            || msg[8..16] != u64::from(round).to_le_bytes()
            || msg[16..24] != obj.to_le_bytes()
        {
            return Err("响应与本轮的队列对象不符".into());
        }
        if event == 2 {
            stream.read_exact(&mut msg[48..])?;
            let start = u64::from_le_bytes(msg[24..32].try_into()?);
            let end = u64::from_le_bytes(msg[32..40].try_into()?);
            times[i] = end.checked_sub(start).ok_or("GPU 时间戳倒退")?;
            if msg[40..48] != [0; 8] || msg[48..] != [value(seed, round, lane); 8] {
                return Err("GPU 返回错误或缓冲样本不符".into());
            }
        }
        phases[i] = event;
    }
    Ok(times)
}

fn main() -> Result<()> {
    let mut args = std::env::args().skip(1);
    let endpoint = args
        .next()
        .ok_or("需要宿主地址和端口")?
        .parse::<SocketAddrV4>()?;
    let width = args.next().ok_or("需要队列数")?.parse::<u8>()?;
    let rounds = args.next().ok_or("需要轮数")?.parse::<u32>()?;
    if args.next().is_some()
        || !(1..=2).contains(&width)
        || !(1..=4096).contains(&rounds)
        || !(endpoint.ip().is_private() || endpoint.ip().is_loopback())
    {
        return Err("仅支持私有地址或回环地址、1 到 2 条队列及 1 到 4096 轮".into());
    }
    let timeout = Duration::from_secs(15);
    let mut stream = TcpStream::connect_timeout(&endpoint.into(), timeout)?;
    stream.set_nodelay(true)?;
    stream.set_read_timeout(Some(timeout))?;
    stream.set_write_timeout(Some(timeout))?;
    let mut hello = b"RGFX04\n".to_vec();
    hello.push(width);
    hello.extend(rounds.to_le_bytes());
    stream.write_all(&hello)?;
    let mut seed = [0];
    stream.read_exact(&mut seed)?;
    if seed[0] == 0 {
        return Err("测试种子无效".into());
    }
    let mut batch = Vec::with_capacity(212);
    let mut samples = Vec::with_capacity(rounds as usize);
    for round in 1..=rounds {
        let start = Instant::now();
        for lane in 0..width {
            batch.extend(encode(round, lane, value(seed[0], round, lane))?);
        }
        stream.write_all(&batch)?;
        batch.clear();
        let times = receive(&mut stream, width, round, seed[0])?;
        samples.push((round, start.elapsed().as_nanos(), times));
        // 上一轮的确认与下一轮的提交放在同一写入中。
        batch.extend(round.to_le_bytes());
    }
    batch.extend(b"RGFXPASS\n");
    stream.write_all(&batch)?;
    let mut reply = [0; 9];
    stream.read_exact(&mut reply)?;
    if &reply != b"RGFXPASS\n" {
        return Err("宿主没有确认".into());
    }
    for (seq, ns, [a, b]) in samples {
        println!("{seq} {ns} {a} {b}");
    }
    println!("RGFXPASS");
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    fn event(lane: u8, n: u8) -> Vec<u8> {
        let mut record = vec![lane, n];
        let (kind, size) = if n == 1 {
            (0x406u32, 24u32)
        } else {
            (0x400, 48)
        };
        record.extend(kind.to_le_bytes());
        record.extend(size.to_le_bytes());
        record.extend(1u64.to_le_bytes());
        record.extend((202 + u64::from(lane)).to_le_bytes());
        if n == 2 {
            record.extend(5u64.to_le_bytes());
            record.extend(9u64.to_le_bytes());
            record.extend([0; 8]);
            record.extend([value(11, 1, lane); 8]);
        }
        record
    }

    #[test]
    fn accepts_interleaved_replies_and_rejects_stale_or_crossed_objects() {
        for order in [
            [(0, 1), (1, 1), (1, 2), (0, 2)],
            [(1, 1), (1, 2), (0, 1), (0, 2)],
        ] {
            let mut data = order
                .into_iter()
                .flat_map(|(i, n)| event(i, n))
                .collect::<Vec<_>>();
            assert_eq!(receive(&mut &data[..], 2, 1, 11).unwrap(), [4, 4]);
            assert!(receive(&mut &data[..], 2, 2, 11).is_err());
            for index in [0, 1, 2, 6, 10, 18, data.len() - 9, data.len() - 1] {
                data[index] ^= 1;
                assert!(receive(&mut &data[..], 2, 1, 11).is_err());
                data[index] ^= 1;
            }
        }
    }

    #[test]
    fn encoder_addresses_two_separate_buffers() {
        for round in [1, 127, 255, 512, 4096] {
            for lane in 0..2 {
                let packet = encode(round, lane, 19).unwrap();
                let queue = (2u64 << 40) + 1 + 2 * u64::from(lane);
                assert_eq!(packet[8..16], u64::from(round).to_le_bytes());
                assert_eq!(packet[16..24], queue.to_le_bytes());
                assert_eq!(packet[56..64], (queue + 1).to_le_bytes());
            }
        }
        assert!(encode(0, 0, 19).is_err());
        assert!(encode(1, 2, 19).is_err());
    }
}
