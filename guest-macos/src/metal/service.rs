use crate::metal_wire::Table;
use crate::{
    device::{Backend, COMPLETE, DOWNLOAD, QUEUE, SIZE, SUBMIT, UPLOAD, require},
    link::Link,
};
use reims_vgpu_graphics::region::Region;
use reims_vgpu_graphics::wire::*;
use std::io::{Error, Result};
use std::{
    io::{Read, Write},
    os::unix::net::UnixStream,
    sync::{Arc, mpsc},
    time::Duration,
};
use zerocopy::{FromBytes, IntoBytes};

enum Event {
    Kick,
    Wake,
    Drain,
    Command,
    Control(Vec<u8>),
    End,
    Closed,
}

fn next(client: &mut UnixStream) -> Result<Event> {
    let mut head = [0; 4];
    client.read_exact(&mut head)?;
    match u32::from_le_bytes(head) {
        0 => Ok(Event::Kick),
        1 => Ok(Event::Drain),
        u32::MAX => Ok(Event::End),
        n @ 16..=8192 if n.is_multiple_of(8) => {
            let mut msg = vec![0; n as usize];
            client.read_exact(&mut msg)?;
            let (h, _) = RgfxMsgHeader::read_from_prefix(&msg)
                .map_err(|_| Error::other("控制消息不完整"))?;
            require(h.size == n, "控制消息长度不符")?;
            Ok(Event::Control(msg))
        }
        _ => Err(Error::other("意外的设备请求")),
    }
}

fn request(host: &mut Link, op: u32, body: &[u8], out: &mut [u8]) -> Result<()> {
    let mut msg = Vec::with_capacity(8 + body.len());
    msg.extend(op.to_le_bytes());
    msg.extend((body.len() as u32).to_le_bytes());
    msg.extend(body);
    host.write_all(&msg)?;
    host.read_exact(out)
}

#[derive(Default)]
struct Stats {
    commands: u64,
    created: u64,
    released: u64,
    uploaded: u64,
    downloaded: u64,
    bells: u64,
    gpu_ns: u64,
}

fn execute(
    device: &Backend,
    region: &Region,
    host: &mut Link,
    table: &mut Table,
    stats: &mut Stats,
) -> Result<()> {
    let seq = stats.commands + 1;
    let (poster, cmd, id) = device.receive(seq)?;
    let packet = table.decode(seq, &cmd)?;
    require(
        packet.id == id && packet.bindings.is_none() && (packet.dst.is_some() || packet.texture.is_some()),
        "完成对象或目标不符",
    )?;
    let (src, dst) = (packet.src, packet.dst);
    if let Some(src) = src {
        let mut upload = Vec::with_capacity(12 + src.len as usize);
        upload.extend(src.id.to_le_bytes());
        upload.extend(src.offset.to_le_bytes());
        upload.resize(12 + src.len as usize, 0);
        require(
            region.read_into(src.base + u64::from(src.offset), &mut upload[12..]),
            "读取源缓冲区失败",
        )?;
        let mut ok = [0; 1];
        request(host, 3, &upload, &mut ok)?;
        require(ok == [3], "上传失败")?;
        table.note_upload(src.id, u64::from(src.offset), u64::from(src.len))?;
        stats.uploaded += u64::from(src.len);
    }
    let mut events = [0; 48];
    request(host, 5, &cmd, &mut events)?;
    let done =
        RgfxCbComplete::read_from_bytes(&events).map_err(|_| Error::other("GPU 事件不完整"))?;
    require(
        done.header.r#type == RGFX_EVT_CB_COMPLETE
            && done.header.size == 48
            && done.header.seqno == seq
            && done.cb_obj_id == id
            && done.status == RGFX_CB_OK
            && done.error_code == 0
            && done.gpu_end_ns >= done.gpu_start_ns,
        "GPU 事件状态或时间错误",
    )?;
    if let Some(dst) = dst {
        table.note_readback(dst.id, u64::from(dst.offset), u64::from(dst.len))?;
        let mut query = [0; 16];
        query[..8].copy_from_slice(&dst.id.to_le_bytes());
        query[8..12].copy_from_slice(&dst.offset.to_le_bytes());
        query[12..].copy_from_slice(&dst.len.to_le_bytes());
        let mut data = vec![0; dst.len as usize];
        request(host, 4, &query, &mut data)?;
        require(
            region.write(dst.base + u64::from(dst.offset), &data),
            "写入目标缓冲区失败",
        )?;
        stats.downloaded += u64::from(dst.len);
    }
    // 目标字节已写回，发布完成记录后才允许原生 MTLCommandBuffer 的回调读取。
    poster.post(done.as_bytes());
    stats.commands = seq;
    stats.gpu_ns += done.gpu_end_ns - done.gpu_start_ns;
    Ok(())
}

pub fn serve(
    region: Arc<Region>,
    mut client: UnixStream,
    writer: std::io::PipeWriter,
) -> Result<()> {
    let mut host = Link::Stdio;
    host.write_all(b"RGFX07\n")?;
    let mut seed = [0];
    host.read_exact(&mut seed)?;
    let mut caps = vec![0; 16 + size_of::<RgfxDeviceInfo>()];
    request(&mut host, 7, &[], &mut caps)?;
    let layout = [
        SIZE as u64,
        SUBMIT.0,
        COMPLETE.0,
        u64::from(SUBMIT.1),
        u64::from(COMPLETE.1),
        UPLOAD,
        DOWNLOAD,
        u64::from(seed[0]),
    ];
    client.write_all(layout.as_bytes())?;
    client.write_all(&caps)?;
    let Event::Control(msg) = next(&mut client)? else {
        return Err(Error::other("缺少队列创建"));
    };
    let create =
        RgfxQueueCreate::read_from_bytes(&msg).map_err(|_| Error::other("队列创建数据不完整"))?;
    let (send, events) = mpsc::channel();
    let mut input = client.try_clone()?;
    let notices = send.clone();
    let irq = send.clone();
    let device = Backend::open(
        region.clone(),
        create,
        move || {
            let _ = notices.send(Event::Command);
        },
        move || {
            let _ = irq.send(Event::Wake);
        },
    )?;
    let mut interrupts = Some(writer);
    let mut raised = 0u64;
    let mut serial = 3u64;
    client.write_all(&serial.to_le_bytes())?;
    std::thread::spawn(move || {
        loop {
            let event = next(&mut input).unwrap_or(Event::Closed);
            let stop = matches!(event, Event::End | Event::Closed);
            if send.send(event).is_err() || stop {
                break;
            }
        }
    });
    let mut table = Table::default();
    let mut closed = false;
    let mut stats = Stats::default();
    loop {
        match events
            .recv_timeout(Duration::from_secs(20))
            .map_err(|_| Error::other("等待 Metal 客户端超时"))?
        {
            Event::Kick => {
                device.kick();
                stats.bells += 1;
            }
            Event::Wake => {
                if let Some(writer) = interrupts.as_mut() {
                    writer.write_all(&[1])?;
                    raised += 1;
                }
            }
            Event::Drain => {
                require(
                    interrupts.take().is_some() && raised > 0,
                    "未收到设备中断或重复停止",
                )?;
                client.write_all(&raised.to_le_bytes())?;
            }
            Event::Command => {
                require(
                    !closed
                        && interrupts.is_some()
                        && stats.commands < crate::metal_wire::MAX_COMMANDS,
                    "队列已关闭或超限",
                )?;
                execute(&device, &region, &mut host, &mut table, &mut stats)?;
            }
            Event::Control(data) => {
                let tag = u32::from_le_bytes(data[..4].try_into().unwrap());
                let mut reflection = None;
                match tag {
                    RGFX_CMD_RENDER_PIPELINE_CREATE if !closed => {
                        let id = table.create_pipeline(&data)?;
                        let mut reply = [0; 1 + size_of::<RgfxPipelineReflection>()];
                        request(&mut host, 1, &data, &mut reply)?;
                        let info = RgfxPipelineReflection::read_from_bytes(&reply[1..])
                            .map_err(|_| Error::other("管线回复长度错误"))?;
                        require(
                            reply[0] == 1
                                && info.obj_id == id
                                && info.header.r#type == RGFX_EVT_PIPELINE_REFLECTION
                                && info.kind == RGFX_PIPELINE_KIND_RENDER
                                && info.status == RGFX_PIPELINE_OK,
                            "绘制管线未获确认",
                        )?;
                        reflection = Some(info);
                        stats.created += 1;
                    }
                    RGFX_CMD_BUFFER_OVER_HOST_MEMORY
                    | RGFX_CMD_FENCE_CREATE
                    | RGFX_CMD_LIBRARY_CREATE
                    | RGFX_CMD_TEXTURE_CREATE
                        if !closed =>
                    {
                        if tag == RGFX_CMD_TEXTURE_CREATE {
                            table.create_texture(&data)?;
                        } else if tag == RGFX_CMD_LIBRARY_CREATE {
                            table.create_library(&data)?;
                        } else {
                            table.create(&data)?;
                        }
                        let mut reply = [0];
                        request(&mut host, 1, &data, &mut reply)?;
                        require(reply == [1], "创建对象未确认")?;
                        stats.created += 1;
                    }
                    RGFX_CMD_OBJECT_DESTROY => {
                        let destroy = RgfxObjectDestroy::read_from_bytes(&data)
                            .map_err(|_| Error::other("销毁命令不完整"))?;
                        if destroy.obj_id == QUEUE {
                            require(!closed, "队列重复销毁")?;
                            closed = true;
                        } else {
                            table.release(destroy.obj_id)?;
                            let mut ack = [0];
                            request(&mut host, 2, &destroy.obj_id.to_le_bytes(), &mut ack)?;
                            require(ack == [2], "缓冲释放失败")?;
                            stats.released += 1;
                        }
                    }
                    _ => return Err(Error::other(format!("未支持的 Metal 控制请求 {tag:#x}"))),
                }
                serial += 1;
                client.write_all(&serial.to_le_bytes())?;
                if let Some(info) = reflection {
                    client.write_all(info.as_bytes())?;
                }
            }
            Event::Closed => return Err(Error::other("Metal 应用提前断开")),
            Event::End => break,
        }
    }
    require(
        closed
            && interrupts.is_none()
            && table.empty()
            && stats.created == stats.released
            && stats.commands > 0,
        "Metal 资源未释放",
    )?;
    let (submitted, completed) = device.close(stats.commands)?;
    let mut ack = [0; 9];
    request(&mut host, 6, &[], &mut ack)?;
    require(&ack == b"RGFXPASS\n", "宿主清理失败")?;
    eprintln!(
        "METAL_SERVICE commands={} created={} released={} upload={} readback={} bells={} interrupts={raised} submit_bytes={submitted} complete_bytes={completed} gpu_ns={}",
        stats.commands,
        stats.created,
        stats.released,
        stats.uploaded,
        stats.downloaded,
        stats.bells,
        stats.gpu_ns
    );
    client.write_all(&stats.commands.to_le_bytes())
}
