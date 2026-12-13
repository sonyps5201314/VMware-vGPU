use std::{
    io::{Read, Write},
    net::{SocketAddrV4, TcpStream},
    time::Duration,
};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;
unsafe extern "C" {
    fn vgpu_buffer_blit(
        seq: u64,
        src: u64,
        dst: u64,
        src_offset: u32,
        dst_offset: u32,
        len: u32,
        value: u8,
        out: *mut u8,
        capacity: u32,
    ) -> u32;
}

pub struct Session {
    stream: TcpStream,
    seq: u64,
    pub seed: u8,
}

pub struct Buffer {
    id: u64,
    length: u32,
}

impl Buffer {
    fn check(&self, offset: u32, n: usize) -> Result<()> {
        if n == 0 || offset > self.length || n > (self.length - offset) as usize {
            return Err("缓冲区范围错误".into());
        }
        Ok(())
    }
}

impl Session {
    pub fn connect(addr: SocketAddrV4) -> Result<Self> {
        if !(addr.ip().is_private() || addr.ip().is_loopback()) {
            return Err("仅允许私有地址或回环".into());
        }
        let t = Duration::from_secs(15);
        let mut stream = TcpStream::connect_timeout(&addr.into(), t)?;
        stream.set_nodelay(true)?;
        stream.set_read_timeout(Some(t))?;
        stream.set_write_timeout(Some(t))?;
        stream.write_all(b"RGFX05\n")?;
        let mut seed = [0];
        stream.read_exact(&mut seed)?;
        if seed[0] == 0 {
            return Err("无效的连接响应".into());
        }
        Ok(Self {
            stream,
            seq: 0,
            seed: seed[0],
        })
    }

    fn request(&mut self, op: u32, body: &[u8], response: &mut [u8]) -> Result<()> {
        let len = u32::try_from(body.len())?;
        let mut msg = Vec::with_capacity(8 + body.len());
        msg.extend(op.to_le_bytes());
        msg.extend(len.to_le_bytes());
        msg.extend(body);
        self.stream.write_all(&msg)?;
        self.stream.read_exact(response)?;
        Ok(())
    }

    pub fn create(&mut self, length: u32) -> Result<Buffer> {
        if !(1..=65536).contains(&length) {
            return Err("缓冲容量错误".into());
        }
        let mut reply = [0; 8];
        self.request(1, &length.to_le_bytes(), &mut reply)?;
        let id = u64::from_le_bytes(reply);
        if id == 0 {
            return Err("缓冲分配失败".into());
        }
        Ok(Buffer { id, length })
    }

    pub fn release(&mut self, b: Buffer) -> Result<()> {
        let mut ok = [0];
        self.request(2, &b.id.to_le_bytes(), &mut ok)?;
        if ok != [2] {
            return Err("释放未确认".into());
        }
        Ok(())
    }

    pub fn upload(&mut self, b: &Buffer, pos: u32, data: &[u8]) -> Result<()> {
        b.check(pos, data.len())?;
        let mut body = Vec::with_capacity(12 + data.len());
        body.extend(b.id.to_le_bytes());
        body.extend(pos.to_le_bytes());
        body.extend(data);
        let mut ok = [0];
        self.request(3, &body, &mut ok)?;
        if ok != [3] {
            return Err("上传未确认".into());
        }
        Ok(())
    }

    pub fn read(&mut self, b: &Buffer, pos: u32, bytes: &mut [u8]) -> Result<()> {
        b.check(pos, bytes.len())?;
        let mut body = [0; 16];
        body[..8].copy_from_slice(&b.id.to_le_bytes());
        body[8..12].copy_from_slice(&pos.to_le_bytes());
        body[12..].copy_from_slice(&(bytes.len() as u32).to_le_bytes());
        self.request(4, &body, bytes)
    }

    pub fn fill(&mut self, b: &Buffer, pos: u32, len: u32, byte: u8) -> Result<()> {
        b.check(pos, len as usize)?;
        self.submit(0, b.id, 0, pos, len, byte)
    }

    pub fn copy(
        &mut self,
        src: &Buffer,
        src_pos: u32,
        dst: &Buffer,
        dst_pos: u32,
        len: u32,
    ) -> Result<()> {
        src.check(src_pos, len as usize)?;
        dst.check(dst_pos, len as usize)?;
        self.submit(src.id, dst.id, src_pos, dst_pos, len, 0)
    }

    fn submit(&mut self, src: u64, dst: u64, from: u32, to: u32, len: u32, byte: u8) -> Result<()> {
        let mut cmd = [0; 896];
        let seq = self.seq + 1;
        let n =
            unsafe { vgpu_buffer_blit(seq, src, dst, from, to, len, byte, cmd.as_mut_ptr(), 896) };
        let expected = if src == 0 { 104 } else { 112 };
        if n != expected {
            return Err("操作无法编码".into());
        }
        let mut events = [0; 72];
        self.request(5, &cmd[..n as usize], &mut events)?;
        for (at, tag, size) in [(0, 0x406u32, 24u32), (24, 0x400, 48)] {
            if events[at..at + 4] != tag.to_le_bytes()
                || events[at + 4..at + 8] != size.to_le_bytes()
                || events[at + 8..at + 16] != seq.to_le_bytes()
                || events[at + 16..at + 24] != (200 + seq).to_le_bytes()
            {
                return Err("事件顺序或对象错误".into());
            }
        }
        if events[64..] != [0; 8]
            || u64::from_le_bytes(events[56..64].try_into()?)
                < u64::from_le_bytes(events[48..56].try_into()?)
        {
            return Err("GPU 未完成或时间错误".into());
        }
        self.seq = seq;
        Ok(())
    }

    pub fn finish(mut self) -> Result<()> {
        let mut ack = [0; 9];
        self.request(6, &[], &mut ack)?;
        if &ack != b"RGFXPASS\n" {
            return Err("连接结束状态错误".into());
        }
        Ok(())
    }
}
