//! 客体内的 Reims 设备服务。提交和完成使用上游协议，控制环由本进程管理。
use reims_vgpu_graphics::{
    CompletionPoster, Device, FixedScreen, Host, Mode, region::Region, wire::*,
};
use std::{
    io::{Error, Result},
    sync::{
        Arc,
        atomic::{AtomicU64, Ordering},
        mpsc,
    },
    time::{Duration, Instant},
};
use zerocopy::{FromBytes, IntoBytes};

pub const CONTEXT: u32 = 2;
pub const QUEUE: u64 = ((CONTEXT as u64) << RGFX_CONTEXT_OBJ_ID_SHIFT) + 1;
const HEADER: u64 = RGFX_RING_HEADER_SIZE as u64;
const CONSUMER: u64 = std::mem::offset_of!(RgfxRingHeader, consumer) as u64;
const COMPLETED: u64 = std::mem::offset_of!(RgfxRingHeader, completed_seqno) as u64;
pub const SUBMIT: Ring = Ring(RGFX_CONTEXT_ALLOCATIONS_OFFSET, 0x8000);
pub const COMPLETE: Ring = Ring(SUBMIT.0 + 0x10000, 0x4000);
pub const UPLOAD: u64 = SUBMIT.0 + 0x20000;
pub const DOWNLOAD: u64 = UPLOAD + 0x20000;
pub const SIZE: usize = (DOWNLOAD + 0x20000) as usize;
const CONTROL: Ring = Ring(RGFX_CONTROL_SUBMIT_OFFSET, RGFX_CONTROL_RING_DATA_SIZE);
const ANSWERS: Ring = Ring(RGFX_CONTROL_COMPLETE_OFFSET, RGFX_CONTROL_RING_DATA_SIZE);

pub fn require(ok: bool, msg: &'static str) -> Result<()> {
    if ok { Ok(()) } else { Err(Error::other(msg)) }
}

#[derive(Clone, Copy)]
pub struct Ring(pub u64, pub u32);

impl Ring {
    fn counters(self, region: &Region) -> Result<(u64, u64)> {
        let produced = region
            .load_u64(self.0)
            .ok_or_else(|| Error::other("缺少生产计数"))?;
        let consumed = region
            .load_u64(self.0 + CONSUMER)
            .ok_or_else(|| Error::other("缺少消费计数"))?;
        require(
            (produced | consumed).is_multiple_of(8)
                && produced.wrapping_sub(consumed) <= self.1.into(),
            "环计数不合法",
        )?;
        Ok((produced, consumed))
    }

    fn publish(self, region: &Region, field: u64, count: u64) {
        let pos = self.0 + field;
        assert!(region.contains(pos, 8) && pos.is_multiple_of(8));
        // 仅更新页对齐映射内由本端独占写入的计数。与设备端的原子获取配对。
        unsafe { AtomicU64::from_ptr(region.base().add(pos as usize).cast()) }
            .store(count, Ordering::Release);
    }

    pub fn push(self, region: &Region, msg: &[u8]) -> Result<()> {
        let (head, _) =
            RgfxMsgHeader::read_from_prefix(msg).map_err(|_| Error::other("消息头截断"))?;
        let n = msg.len() as u64;
        let size = u64::from(self.1);
        require(
            n == u64::from(head.size)
                && n.is_multiple_of(8)
                && n <= size
                && head.r#type != RGFX_MSG_PAD,
            "提交大小或类型错误",
        )?;
        let (p, c) = self.counters(region)?;
        let tail = size - p % size;
        let pad = if tail < n { tail } else { 0 };
        require(p.wrapping_sub(c) + n + pad <= size, "提交环已满")?;
        let data = self.0 + HEADER;
        if pad > 0 {
            let mut bytes = [0; 8];
            bytes[4..].copy_from_slice(&(pad as u32).to_le_bytes());
            require(region.write(data + p % size, &bytes), "填充越界")?;
        }
        let at = p.wrapping_add(pad);
        require(region.write(data + at % size, msg), "提交越界")?;
        self.publish(region, 0, at.wrapping_add(n));
        Ok(())
    }

    pub fn pop(self, region: &Region, out: &mut [u8], kind: u32, seq: u64) -> Result<()> {
        let size = u64::from(self.1);
        let deadline = Instant::now() + Duration::from_secs(5);
        loop {
            let (p, c) = self.counters(region)?;
            if p == c {
                require(Instant::now() < deadline, "等待设备事件超时")?;
                std::thread::sleep(Duration::from_micros(100));
                continue;
            }
            let at = self.0 + HEADER + c % size;
            let mut bytes = [0; 8];
            require(region.read_into(at, &mut bytes), "事件头越界")?;
            let tag = u32::from_le_bytes(bytes[..4].try_into().unwrap());
            let len = u64::from(u32::from_le_bytes(bytes[4..].try_into().unwrap()));
            let tail = size - c % size;
            require(
                len >= 8 && len.is_multiple_of(8) && len <= tail && len <= p.wrapping_sub(c),
                "事件长度不合法",
            )?;
            if tag == RGFX_MSG_PAD {
                require(len == tail, "填充未到环尾")?;
                self.publish(region, CONSUMER, c.wrapping_add(len));
                continue;
            }
            require(
                len == out.len() as u64 && region.read_into(at, out),
                "事件长度不符",
            )?;
            let (head, _) =
                RgfxMsgHeader::read_from_prefix(out).map_err(|_| Error::other("事件头截断"))?;
            require(
                head.r#type == kind && head.seqno == seq && u64::from(head.size) == len,
                "事件类型或序号不符",
            )?;
            self.publish(region, CONSUMER, c.wrapping_add(len));
            return Ok(());
        }
    }
}

struct Forward {
    pending: mpsc::Sender<(CompletionPoster, Vec<u8>)>,
    notify: Box<dyn Fn() + Send + Sync>,
    interrupt: Box<dyn Fn() + Send + Sync>,
}
impl Host for Forward {
    fn raise_interrupt(&self, _: u32) {
        (self.interrupt)();
    }
    fn command_buffer(
        &self,
        poster: &CompletionPoster,
        msg: Vec<u8>,
        _: &mut reims_vgpu_graphics::QueueClaim<'_>,
    ) {
        if poster.queue_obj_id() == Some(QUEUE) && self.pending.send((poster.clone(), msg)).is_ok()
        {
            (self.notify)();
        }
    }
}

pub struct Backend {
    device: Device,
    region: Arc<Region>,
    pending: mpsc::Receiver<(CompletionPoster, Vec<u8>)>,
}

fn header<T>(kind: u32, seqno: u64) -> RgfxMsgHeader {
    RgfxMsgHeader {
        r#type: kind,
        seqno,
        size: size_of::<T>() as u32,
    }
}

impl Backend {
    pub fn new(region: Arc<Region>) -> Result<Self> {
        let create = RgfxQueueCreate {
            header: header::<RgfxQueueCreate>(RGFX_CMD_QUEUE_CREATE, 3),
            obj_id: QUEUE,
            submit_offset: SUBMIT.0,
            complete_offset: COMPLETE.0,
            submit_data_size: SUBMIT.1,
            complete_data_size: COMPLETE.1,
            priority: 0,
            vector: 3,
        };
        Self::open(region, create, || {}, || {})
    }

    pub fn open(
        region: Arc<Region>,
        mut create: RgfxQueueCreate,
        notify: impl Fn() + Send + Sync + 'static,
        interrupt: impl Fn() + Send + Sync + 'static,
    ) -> Result<Self> {
        require(
            create.header.r#type == RGFX_CMD_QUEUE_CREATE
                && create.header.size as usize == size_of::<RgfxQueueCreate>()
                && create.obj_id == QUEUE
                && (create.submit_offset, create.submit_data_size) == (SUBMIT.0, SUBMIT.1)
                && (create.complete_offset, create.complete_data_size) == (COMPLETE.0, COMPLETE.1)
                && create.priority == 0
                && matches!(create.vector, 0 | 3),
            "队列创建请求与共享区不匹配",
        )?;
        create.header.seqno = 3;
        let (tx, pending) = mpsc::channel();
        let screen = FixedScreen(Mode {
            width: 128,
            height: 128,
            refresh_mhz: 60000,
            scale_120ths: 120,
        });
        let host = Forward {
            pending: tx,
            notify: Box::new(notify),
            interrupt: Box::new(interrupt),
        };
        let device = Device::new(region.clone(), Box::new(host), Box::new(screen))
            .ok_or_else(|| Error::other("Reims 设备初始化失败"))?;
        require(
            device.mmio_read(RGFX_REG_MAGIC.into()) == RGFX_MAGIC
                && device.mmio_read(RGFX_REG_VERSION.into()) == RGFX_VERSION,
            "Reims 版本不符",
        )?;
        device.mmio_write(RGFX_REG_STATUS.into(), RGFX_STATUS_DRIVER_READY);
        for (i, ring) in [SUBMIT, COMPLETE].into_iter().enumerate() {
            let grant = RgfxBlockGrant {
                header: header::<RgfxBlockGrant>(RGFX_CMD_BLOCK_GRANT, i as u64 + 1),
                context: CONTEXT,
                reserved_14: 0,
                offset: ring.0,
                size: HEADER + u64::from(ring.1),
            };
            CONTROL.push(&region, grant.as_bytes())?;
        }
        CONTROL.push(&region, create.as_bytes())?;
        let backend = Self {
            device,
            region,
            pending,
        };
        backend.control(3)?;
        require(backend.device.queue_count() == 1, "队列未建立")?;
        Ok(backend)
    }

    fn control(&self, seq: u64) -> Result<()> {
        self.device
            .mmio_write(RGFX_REG_DOORBELL.into(), RGFX_CONTROL_RING_ID);
        let mut answer = RgfxComplete::default();
        ANSWERS.pop(&self.region, answer.as_mut_bytes(), RGFX_EVT_COMPLETE, seq)?;
        require(answer.status == RGFX_STATUS_OK, "设备拒绝控制命令")
    }

    pub fn take(&self, seq: u64) -> Result<(CompletionPoster, Vec<u8>)> {
        self.kick();
        let (poster, msg, cb) = self.receive(seq)?;
        require(cb == 200 + seq, "图形探针提交对象不符")?;
        Ok((poster, msg))
    }

    pub fn kick(&self) {
        self.device
            .mmio_write(RGFX_REG_DOORBELL.into(), SUBMIT.0 as u32);
    }

    pub fn receive(&self, seq: u64) -> Result<(CompletionPoster, Vec<u8>, u64)> {
        let (poster, msg) = self
            .pending
            .recv_timeout(Duration::from_secs(5))
            .map_err(|_| Error::other("设备未收到命令缓冲区"))?;
        let (cb, ops) = reims_vgpu_graphics::ops::RgfxCommandBuffer::read_from_prefix(&msg)
            .map_err(|_| Error::other("无效命令缓冲区"))?;
        if cb.header.r#type != RGFX_CMD_COMMAND_BUFFER
            || cb.header.seqno != seq
            || cb.queue_obj_id != QUEUE
            || cb.op_bytes != ops.len() as u64
            || cb.header.size as usize != msg.len()
        {
            return Err(Error::other(format!(
                "设备期望命令 {seq}，收到 {cb:?}，实际长度 {}",
                msg.len()
            )));
        }
        Ok((poster, msg, cb.cb_obj_id))
    }

    pub fn close(self, seq: u64) -> Result<(u64, u64)> {
        let (p, c) = SUBMIT.counters(&self.region)?;
        let (w, r) = COMPLETE.counters(&self.region)?;
        require(
            p == c && w == r && self.region.load_u64(COMPLETE.0 + COMPLETED) == Some(seq),
            "命令或完成事件未全部消费",
        )?;
        let destroy = RgfxObjectDestroy {
            header: header::<RgfxObjectDestroy>(RGFX_CMD_OBJECT_DESTROY, 4),
            obj_id: QUEUE,
        };
        let close = RgfxContextClose {
            header: header::<RgfxContextClose>(RGFX_CMD_CONTEXT_CLOSE, 5),
            context: CONTEXT,
            reserved_14: 0,
        };
        CONTROL.push(&self.region, destroy.as_bytes())?;
        CONTROL.push(&self.region, close.as_bytes())?;
        self.control(5)?;
        require(self.device.queue_count() == 0, "队列未销毁")?;
        Ok((p, w))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn upstream_device_serves_and_releases_wrapped_queue() -> Result<()> {
        let region = Arc::new(Region::new(SIZE).unwrap());
        let backend = Backend::new(region.clone())?;
        for seq in 1..=400 {
            let cmd = crate::draw::encode(seq, seq as u8);
            SUBMIT.push(&region, &cmd)?;
            let (poster, received) = backend.take(seq)?;
            assert_eq!(received, cmd);
            for (tag, size) in [(RGFX_EVT_CB_SUBMITTED, 24), (RGFX_EVT_CB_COMPLETE, 48)] {
                let mut event = vec![0; size];
                event[..4].copy_from_slice(&tag.to_le_bytes());
                event[4..8].copy_from_slice(&(size as u32).to_le_bytes());
                event[8..16].copy_from_slice(&seq.to_le_bytes());
                event[16..24].copy_from_slice(&(seq + 200).to_le_bytes());
                poster.post(&event);
                let mut got = vec![0; size];
                COMPLETE.pop(&region, &mut got, tag, seq)?;
                assert_eq!(got, event);
            }
        }
        let (p, w) = backend.close(400)?;
        assert!(p > 400 * 896 && w > 400 * 72);
        Ok(())
    }

    #[test]
    fn ring_rejects_corrupt_or_unconsumed_records() -> Result<()> {
        let region = Region::new(4096).unwrap();
        let ring = Ring(0, 128);
        let msg = crate::packet::fill(1, 33);
        assert!(ring.push(&region, &msg[..96]).is_err());
        ring.push(&region, &msg)?;
        assert!(ring.push(&region, &msg).is_err());
        let mut got = [0; 104];
        assert!(
            ring.pop(&region, &mut got, RGFX_CMD_COMMAND_BUFFER, 2)
                .is_err()
        );
        assert_eq!(ring.counters(&region)?, (104, 0));
        ring.pop(&region, &mut got, RGFX_CMD_COMMAND_BUFFER, 1)?;
        ring.push(&region, &msg)?;
        assert!(region.write(HEADER + 108, &8u32.to_le_bytes()));
        assert!(
            ring.pop(&region, &mut got, RGFX_CMD_COMMAND_BUFFER, 1)
                .is_err()
        );
        ring.publish(&region, 0, 256);
        assert!(ring.counters(&region).is_err());
        Ok(())
    }
}
