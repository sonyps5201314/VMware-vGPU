//! 两个进程共享 Reims 环和数据区。继承的本地套接字只传启动参数、门铃、通知和回执。
use crate::{Channel, Submission, device::*, draw, link, surface::Surface};
use reims_vgpu_graphics::{
    region::Region,
    wire::{RGFX_EVT_CB_COMPLETE, RGFX_EVT_CB_SUBMITTED},
};
use std::{
    fs::{File, OpenOptions},
    io::{self, Error, Read, Result, Write},
    os::{
        fd::{AsFd, AsRawFd, OwnedFd},
        unix::{fs::OpenOptionsExt, net::UnixStream, process::CommandExt},
    },
    process::{Command, Stdio},
    sync::Arc,
    time::Duration,
};

fn mapping(file: &File) -> Result<Region> {
    require(file.metadata()?.len() == SIZE as u64, "共享区大小无效")?;
    let memory = memmap2::MmapOptions::new().len(SIZE).map_raw(file)?;
    // 两端各映射一次。双方映射好新建的零填充文件后才启动设备，Region 独占本进程的映射。
    unsafe { Region::over(memory.as_mut_ptr(), SIZE, Box::new(memory)) }
        .ok_or_else(|| Error::other("设备区映射失败"))
}

fn timed(stream: UnixStream) -> Result<UnixStream> {
    stream.set_read_timeout(Some(Duration::from_secs(30)))?;
    stream.set_write_timeout(Some(Duration::from_secs(30)))?;
    Ok(stream)
}

fn bytes<const N: usize>(input: &mut impl Read) -> Result<[u8; N]> {
    let mut data = [0; N];
    input.read_exact(&mut data)?;
    Ok(data)
}

fn expect(input: &mut impl Read, value: u8) -> Result<()> {
    require(bytes::<1>(input)? == [value], "无效的设备通知")
}

fn payload(rect: &[u8; 8]) -> Result<usize> {
    draw::payload_len(std::array::from_fn(|i| {
        u16::from_le_bytes([rect[i * 2], rect[i * 2 + 1]])
    }))
    .ok_or_else(|| Error::other("共享图像越界"))
}

pub struct Client {
    socket: UnixStream,
    region: Region,
}

impl Client {
    pub fn inherit() -> Result<Self> {
        let file = File::from(io::stdin().as_fd().try_clone_to_owned()?);
        let socket = UnixStream::from(io::stdout().as_fd().try_clone_to_owned()?);
        Ok(Self {
            socket: timed(socket)?,
            region: mapping(&file)?,
        })
    }
}

impl Channel for Client {
    type Control = UnixStream;
    fn control(&mut self) -> &mut Self::Control {
        &mut self.socket
    }
    fn submit(&mut self, msg: Submission) -> Result<()> {
        require(
            msg.upload.len() <= draw::IMAGE_BYTES + 8 && self.region.write(UPLOAD, &msg.upload),
            "上传范围错误",
        )?;
        SUBMIT.push(&self.region, &msg.command)?;
        self.socket.write_all(&[1])
    }
    fn submitted(&mut self, seq: u64, out: &mut [u8]) -> Result<()> {
        expect(&mut self.socket, 2)?;
        COMPLETE.pop(&self.region, out, RGFX_EVT_CB_SUBMITTED, seq)
    }
    fn completed(&mut self, seq: u64, out: &mut [u8]) -> Result<()> {
        expect(&mut self.socket, 3)?;
        let (event, sample) = out.split_at_mut(48);
        COMPLETE.pop(&self.region, event, RGFX_EVT_CB_COMPLETE, seq)?;
        require(self.region.read_into(DOWNLOAD, sample), "读回摘要越界")
    }
    fn pixels<'a>(&mut self, surface: &'a mut Surface, hash: u64) -> Result<(&'a [u8], usize)> {
        let mut rect = [0; 8];
        require(
            self.region.read_into(DOWNLOAD + 8, &mut rect),
            "读回矩形越界",
        )?;
        let data = self
            .region
            .read(DOWNLOAD + 16, payload(&rect)?)
            .ok_or_else(|| Error::other("读回数据越界"))?;
        surface.read(&mut rect.as_slice().chain(data.as_slice()), hash)
    }
}

fn bridge(region: Arc<Region>, mut client: UnixStream) -> Result<()> {
    let hello = bytes::<7>(&mut client)?;
    require(&hello == b"RGFX06\n", "映射模式要求图像回传")?;
    let backend = Backend::new(region.clone())?;
    let mut host = link::Link::Stdio;
    host.write_all(&hello)?;
    client.write_all(&bytes::<1>(&mut host)?)?;
    let count = u32::from_le_bytes(bytes(&mut client)?);
    require((1..=1024).contains(&count), "纹理数量超出范围")?;
    host.write_all(&count.to_le_bytes())?;
    let total = u64::from(count) + 4;
    for seq in 1..=total {
        expect(&mut client, 1)?;
        let (poster, cmd) = backend.take(seq)?;
        let n = match seq {
            1 => 0,
            2..=4 => 16,
            _ => {
                let mut rect = [0; 8];
                require(region.read_into(UPLOAD, &mut rect), "上传矩形越界")?;
                8 + payload(&rect)?
            }
        };
        let mut packet = region
            .read(UPLOAD, n)
            .ok_or_else(|| Error::other("上传数据越界"))?;
        packet.extend_from_slice(&cmd);
        host.write_all(&packet)?;
        let submitted = bytes::<24>(&mut host)?;
        check_event(&submitted, RGFX_EVT_CB_SUBMITTED, seq)?;
        poster.post(&submitted);
        client.write_all(&[2])?;
        let complete = bytes::<48>(&mut host)?;
        check_event(&complete, RGFX_EVT_CB_COMPLETE, seq)?;
        require(region.write(DOWNLOAD, &bytes::<8>(&mut host)?), "摘要越界")?;
        if seq > 1 {
            let rect = bytes::<8>(&mut host)?;
            let mut data = vec![0; payload(&rect)?];
            host.read_exact(&mut data)?;
            require(
                region.write(DOWNLOAD + 8, &rect) && region.write(DOWNLOAD + 16, &data),
                "图像越界",
            )?;
        }
        poster.post(&complete);
        client.write_all(&[3])?;
        let mut ack = [0; 11];
        let ack = if seq == 1 {
            &mut ack[..3]
        } else {
            &mut ack[..]
        };
        client.read_exact(ack)?;
        host.write_all(ack)?;
    }
    let done = bytes::<9>(&mut client)?;
    require(&done == b"RGFXPASS\n", "缺少应用完成回执")?;
    let (p, w) = backend.close(total)?;
    eprintln!("REIMS_DEVICE commands={total} submit_bytes={p} complete_bytes={w} queues_left=0");
    host.write_all(&done)
}

fn check_event(data: &[u8], tag: u32, seq: u64) -> Result<()> {
    require(
        data[..4] == tag.to_le_bytes()
            && data[4..8] == (data.len() as u32).to_le_bytes()
            && data[8..16] == seq.to_le_bytes()
            && data[16..24] == (200 + seq).to_le_bytes(),
        "Windows 回传事件头错误",
    )
}

pub fn serve(metal: bool) -> Result<()> {
    let exe = std::env::current_exe()?;
    let path = exe.with_file_name(format!(".vgpu-{}", std::process::id()));
    let file = OpenOptions::new()
        .read(true)
        .write(true)
        .mode(0o600)
        .create_new(true)
        .open(&path)?;
    std::fs::remove_file(&path)?;
    file.set_len(SIZE as u64)?;
    let region = Arc::new(mapping(&file)?);
    let (server, peer) = UnixStream::pair()?;
    let server = timed(server)?;
    let mut interrupts = None;
    let mut cmd = if metal {
        let (reader, writer) = io::pipe()?;
        let mut cmd = Command::new(exe.with_file_name("metal-queue"));
        cmd.arg(reader.as_raw_fd().to_string());
        // 只将本次创建的中断管道读端传给子进程，fork 后只调用异步信号安全的 fcntl。
        unsafe {
            cmd.pre_exec(move || {
                if libc::fcntl(reader.as_raw_fd(), libc::F_SETFD, 0) == -1 {
                    return Err(Error::last_os_error());
                }
                Ok(())
            });
        }
        interrupts = Some(writer);
        cmd
    } else {
        let mut cmd = Command::new(exe);
        cmd.arg("--mapped-client").args(std::env::args_os().skip(2));
        cmd
    };
    let mut app = cmd
        .stdin(file)
        .stdout(Stdio::from(OwnedFd::from(peer)))
        .spawn()?;
    drop(cmd);
    eprintln!(
        "REIMS_PROCESSES device={} client={}",
        std::process::id(),
        app.id()
    );
    let result = if let Some(writer) = interrupts {
        crate::metal::serve(region, server, writer)
    } else {
        bridge(region, server)
    };
    if result.is_err() {
        let _ = app.kill();
    }
    let status = app.wait()?;
    result?;
    require(status.success(), "映射应用未正常退出")
}
