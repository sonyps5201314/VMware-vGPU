use crate::ops::{self, blit::*};
use crate::wire::*;
mod guest;
pub use guest::{OutputLink, SURFACE_BYTES};
pub const READ_CHUNK: usize = 512 * 1024;
mod output;
mod render;
use libloading::Library;
use std::{
    ffi::c_void,
    ptr,
    sync::atomic::{AtomicU64, Ordering},
    time::{Duration, Instant},
};
use zerocopy::{FromBytes, IntoBytes};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;
type Handle = *mut c_void;
type Create = unsafe extern "C" fn(*const Config, *mut Handle) -> u32;
type Release = unsafe extern "C" fn(Handle);
type Region = unsafe extern "C" fn(Handle, *mut u64) -> *mut u8;
type Read = unsafe extern "C" fn(Handle, u64) -> u32;
type Write = unsafe extern "C" fn(Handle, u64, u32);
type ReadDisplay = unsafe extern "C" fn(Handle, *mut u8, usize, *mut u32, *mut u32) -> u32;

// 对应锁定版本 reims_vgpu.h 的 RvgGraphicsDeviceConfig，宿主不提供窗口和客户机物理内存。
#[repr(C)]
#[derive(Default)]
struct Config {
    size: u32,
    callbacks: Handle,
    window: Handle,
    map: Handle,
    files: Handle,
    guest_arch: u32,
    pages: u32,
    displays: u32,
    windows: Handle,
    pool_address: u64,
    pool_length: u64,
    pool_memory: u32,
    width: u16,
    height: u16,
    modes: Handle,
    connected: u32,
}

pub struct Native {
    device: Handle,
    base: *mut u8,
    region_bytes: u64,
    read: Read,
    release: Release,
    write: Write,
    read_display: ReadDisplay,
    control: Ring,
    queue_tested: bool,
    trace_slot: Option<u32>,
    output_link: Option<OutputLink>,
    width: u32,
    height: u32,
}
const DATA: u64 = RGFX_CONTROL_RING_DATA_SIZE as u64;
const HEADER: u64 = RGFX_RING_HEADER_SIZE as u64;
#[derive(Default, Copy, Clone)]
struct Ring {
    sq: u64,
    cq: u64,
    posted: u64,
    consumed: u64,
    seq: u64,
}
const CONSUMER: u64 = std::mem::offset_of!(RgfxRingHeader, consumer) as u64;

impl Drop for Native {
    fn drop(&mut self) {
        // 设备独占，所有区域访问均在释放前结束。
        unsafe { (self.release)(self.device) }
    }
}

impl Native {
    pub fn attach_output(&mut self, output: &OutputLink) {
        self.output_link = Some(output.clone());
    }
    pub fn open(width: u16, height: u16) -> Result<Self> {
        Self::open_with_features(width, height, RGFX_FEATURE_CB_SUBMITTED)
    }

    fn open_with_features(width: u16, height: u16, features: u32) -> Result<Self> {
        if width == 0 || height == 0 || u64::from(width) * u64::from(height) * 4 > RGFX_SCANOUT_SPAN
        {
            return Err("不支持的显示尺寸".into());
        }
        let dll = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("target/reims/release/reims_vgpu_c.dll");
        // Reims 的后台任务可活过设备释放。让加载的本地库保留至进程退出。
        static LIB: std::sync::OnceLock<Library> = std::sync::OnceLock::new();
        if LIB.get().is_none() {
            let _ = LIB.set(unsafe { Library::new(dll)? });
        }
        let lib = LIB.get().ok_or("无法加载 Reims 宿主库")?;
        let config = Config {
            size: size_of::<Config>() as u32,
            width,
            height,
            ..Default::default()
        };
        let mut device = ptr::null_mut();
        let mut len = 0;
        // 只加载上游头文件声明的固定 C 接口，所有可选回调和映射均为空。
        let (base, release, read, write, read_display) = unsafe {
            let create = *lib.get::<Create>(b"rvg_graphics_device_create")?;
            let release = *lib.get::<Release>(b"rvg_graphics_device_release")?;
            let region = *lib.get::<Region>(b"rvg_graphics_device_region")?;
            let read = *lib.get::<Read>(b"rvg_graphics_device_mmio_read")?;
            let write = *lib.get::<Write>(b"rvg_graphics_device_mmio_write_taking")?;
            let display = *lib.get::<ReadDisplay>(b"rvg_graphics_device_read_display")?;
            let code = create(&config, &mut device);
            if code != 0 || device.is_null() {
                return Err(format!("Reims 创建设备失败 {code}").into());
            }
            (region(device, &mut len), release, read, write, display)
        };
        let mut dev = Self {
            device,
            base,
            region_bytes: len,
            read,
            release,
            write,
            read_display,
            control: Ring {
                cq: RGFX_CONTROL_COMPLETE_OFFSET,
                ..Ring::default()
            },
            queue_tested: false,
            trace_slot: None,
            output_link: None,
            width: width.into(),
            height: height.into(),
        };
        if base.is_null()
            || !(base as usize).is_multiple_of(8)
            || len < RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0x200000
        {
            return Err("设备共享区域无效".into());
        }
        unsafe {
            if read(device, RGFX_REG_MAGIC.into()) != RGFX_MAGIC {
                return Err("Reims 标识不符".into());
            }
            if read(device, RGFX_REG_FEATURES_LO.into()) & features != features {
                return Err("Reims 设备缺少请求的功能".into());
            }
            write(device, RGFX_REG_DRIVER_FEATURES_LO.into(), features);
            write(device, RGFX_REG_STATUS.into(), RGFX_STATUS_DRIVER_READY);
        }
        let reply = dev.call(RGFX_CMD_GET_DISPLAYS, &[])?;
        let (h, _) = RgfxMsgHeader::read_from_prefix(&reply).map_err(|_| "显示回复不完整")?;
        if h.r#type != RGFX_EVT_DISPLAYS || reply.len() < 48 {
            return Err("查询显示失败".into());
        }
        let (mode, _) = RgfxModeEntry::read_from_prefix(
            &reply[RGFX_DISPLAYS_ENTRIES_OFFSET as usize + size_of::<RgfxDisplayEntry>()..],
        )
        .map_err(|_| "缺少首选模式")?;
        if mode.width != dev.width || mode.height != dev.height {
            return Err(format!("设备模式不同 {mode:?}").into());
        }
        eprintln!("Reims 已就绪，设备区域 {len} 字节，显示模式 {mode:?}");
        Ok(dev)
    }

    fn counter(&self, offset: u64) -> &AtomicU64 {
        // 偏移仅取自固定的环头定义，交接时以 release/acquire 发布和消费。
        unsafe { AtomicU64::from_ptr(self.base.add(offset as usize).cast()) }
    }
    fn call(&mut self, tag: u32, body: &[u8]) -> Result<Vec<u8>> {
        self.control_post(tag, body)?;
        let mut ring = self.control;
        let result = self.receive(&mut ring);
        self.control = ring;
        result
    }
    fn control_post(&mut self, tag: u32, body: &[u8]) -> Result<()> {
        let mut ring = self.control;
        self.post(&mut ring, tag, body)?;
        self.control = ring;
        Ok(())
    }
    fn post(&self, ring: &mut Ring, tag: u32, body: &[u8]) -> Result<()> {
        self.stage(ring, tag, body)?;
        self.publish(ring);
        Ok(())
    }

    fn stage(&self, ring: &mut Ring, tag: u32, body: &[u8]) -> Result<()> {
        let len = size_of::<RgfxMsgHeader>() + body.len();
        if len > DATA as usize || !len.is_multiple_of(8) {
            return Err("命令尺寸错误".into());
        }
        let len = len as u64;
        let tail = DATA - ring.posted % DATA;
        let pad = if len > tail { tail } else { 0 };
        let taken = self.counter(ring.sq + CONSUMER).load(Ordering::Acquire);
        if ring.posted - taken + pad + len > DATA {
            return Err("控制环已满".into());
        }
        ring.seq += 1;
        let msg = RgfxMsgHeader {
            r#type: tag,
            size: len as u32,
            seqno: ring.seq,
        };
        // 只写提交环内尚未发布的连续空间。尾部放不下时按 Reims 协议先填充到环末。
        unsafe {
            if pad > 0 {
                let marker = [RGFX_MSG_PAD, pad as u32];
                ptr::copy_nonoverlapping(
                    marker.as_bytes().as_ptr(),
                    self.base
                        .add((ring.sq + HEADER + ring.posted % DATA) as usize),
                    8,
                );
                ring.posted += pad;
            }
            let dst = self
                .base
                .add((ring.sq + HEADER + ring.posted % DATA) as usize);
            ptr::copy_nonoverlapping(msg.as_bytes().as_ptr(), dst, size_of::<RgfxMsgHeader>());
            ptr::copy_nonoverlapping(
                body.as_ptr(),
                dst.add(size_of::<RgfxMsgHeader>()),
                body.len(),
            );
            ring.posted += len;
        }
        Ok(())
    }

    fn publish(&self, ring: &Ring) {
        // 一组命令全部写完后再公布生产位置，避免后端取到部分批次。
        unsafe {
            self.counter(ring.sq).store(ring.posted, Ordering::Release);
            (self.write)(self.device, RGFX_REG_DOORBELL.into(), ring.sq as u32);
        }
    }
    fn receive(&self, ring: &mut Ring) -> Result<Vec<u8>> {
        let deadline = Instant::now() + Duration::from_secs(5);
        while Instant::now() < deadline {
            if let Some(reply) = self.try_receive(ring)? {
                return Ok(reply);
            }
            std::thread::yield_now();
        }
        Err("等待 Reims 完成环超时".into())
    }

    fn try_receive(&self, ring: &mut Ring) -> Result<Option<Vec<u8>>> {
        self.try_receive_from(ring, ring.seq)
    }
    fn try_receive_from(&self, ring: &mut Ring, first: u64) -> Result<Option<Vec<u8>>> {
        let produced = self.counter(ring.cq).load(Ordering::Acquire);
        while produced != ring.consumed {
            let avail = produced
                .checked_sub(ring.consumed)
                .ok_or("完成环计数回退")?;
            let index = ring.consumed % DATA;
            if !(8..=DATA).contains(&avail) {
                return Err("完成环长度错误".into());
            }
            let src = unsafe { self.base.add((ring.cq + HEADER + index) as usize) };
            let (kind, n) = unsafe {
                (
                    src.cast::<u32>().read(),
                    src.add(4).cast::<u32>().read() as u64,
                )
            };
            if n < 8 || !n.is_multiple_of(8) || n > avail || n > DATA - index {
                return Err("完成包超出边界".into());
            }
            let mut reply = vec![0; n as usize];
            unsafe { ptr::copy_nonoverlapping(src, reply.as_mut_ptr(), reply.len()) }
            ring.consumed += n;
            self.counter(ring.cq + CONSUMER)
                .store(ring.consumed, Ordering::Release);
            if kind == RGFX_MSG_PAD {
                continue;
            }
            let (head, _) = RgfxMsgHeader::read_from_prefix(&reply).map_err(|_| "回复过短")?;
            if head.seqno == 0 {
                continue;
            }
            if !(first..=ring.seq).contains(&head.seqno) {
                return Err("回复序号不一致".into());
            }
            return Ok(Some(reply));
        }
        Ok(None)
    }

    fn setup_queue(&mut self, i: u64) -> Result<Ring> {
        let id = (2u64 << RGFX_CONTEXT_OBJ_ID_SHIFT) + 2 * i + 1;
        self.setup_queue_at(i, id, true)
    }

    fn setup_queue_at(&mut self, i: u64, id: u64, test_buffer: bool) -> Result<Ring> {
        let sq = RGFX_CONTEXT_ALLOCATIONS_OFFSET + i * 0x80000;
        let cq = sq + 0x20000;
        let block = sq + 0x40000;
        let context = 2;
        let regions = [(sq, HEADER + DATA), (cq, HEADER + DATA), (block, 0x10000)];
        for &(offset, size) in &regions[..2 + usize::from(test_buffer)] {
            let grant = RgfxBlockGrant {
                context,
                offset,
                size,
                ..Default::default()
            };
            self.control_post(RGFX_CMD_BLOCK_GRANT, &grant.as_bytes()[16..])?;
        }
        let cmd = RgfxQueueCreate {
            obj_id: id,
            submit_offset: sq,
            complete_offset: cq,
            submit_data_size: DATA as u32,
            complete_data_size: DATA as u32,
            ..Default::default()
        };
        let reply = self.call(RGFX_CMD_QUEUE_CREATE, &cmd.as_bytes()[16..])?;
        let done = RgfxComplete::read_from_bytes(&reply).map_err(|_| "创建队列回复异常")?;
        if done.header.r#type != RGFX_EVT_COMPLETE || done.status != RGFX_STATUS_OK {
            return Err(format!("队列创建失败 {done:?}").into());
        }
        if test_buffer {
            let buffer = RgfxBufferOverHostMemory {
                obj_id: id + 1,
                region_offset: block,
                length: 0x10000,
                ..Default::default()
            };
            self.control_post(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, &buffer.as_bytes()[16..])?;
        }
        Ok(Ring {
            sq,
            cq,
            ..Default::default()
        })
    }

    pub fn check_queues(&mut self) -> Result<()> {
        if self.queue_tested {
            return Err("同一设备只能初始化一组测试队列".into());
        }
        self.queue_tested = true;
        let mut rings = [self.setup_queue(0)?, self.setup_queue(1)?];
        for round in 1..=4u64 {
            for (i, ring) in rings.iter_mut().enumerate() {
                let queue = (2u64 << RGFX_CONTEXT_OBJ_ID_SHIFT) + 2 * i as u64 + 1;
                let fill = RgfxBlitOpFillBuffer {
                    buffer_obj_id: queue + 1,
                    range_location: 0,
                    range_length: 0x10000,
                    value: round as u8 * 17 + i as u8,
                    ..Default::default()
                };
                let mut stream = Vec::new();
                for (tag, body) in [
                    (ops::RGFX_OP_ENCODER_BEGIN_BLIT, &[][..]),
                    (RGFX_OP_BLIT_FILL_BUFFER, fill.as_bytes()),
                    (ops::RGFX_OP_ENCODER_END, &[]),
                    (ops::RGFX_OP_SUBMITTED, &[]),
                ] {
                    let op = ops::RgfxOpHeader {
                        tag,
                        flags: 0,
                        len: 8 + body.len() as u32,
                    };
                    stream.extend_from_slice(op.as_bytes());
                    stream.extend_from_slice(body);
                }
                let cb = ops::RgfxCommandBuffer {
                    queue_obj_id: queue,
                    cb_obj_id: round * 10 + i as u64,
                    op_bytes: stream.len() as u64,
                    ..Default::default()
                };
                let mut payload = cb.as_bytes()[16..].to_vec();
                payload.extend_from_slice(&stream);
                self.post(ring, RGFX_CMD_COMMAND_BUFFER, &payload)?;
            }
            // 两个队列均已提交。只在各自的 CB_COMPLETE 返回之后复用或读取资源。
            for (i, ring) in rings.iter_mut().enumerate().rev() {
                let id = round * 10 + i as u64;
                let mut submitted = false;
                loop {
                    let reply = self.receive(ring)?;
                    let kind = RgfxMsgHeader::read_from_prefix(&reply)
                        .map_err(|_| "事件头错误")?
                        .0
                        .r#type;
                    match kind {
                        RGFX_EVT_CB_SUBMITTED => {
                            let ack = RgfxCbSubmitted::read_from_bytes(&reply)
                                .map_err(|_| "提交事件错误")?;
                            if submitted || ack.cb_obj_id != id {
                                return Err("提交事件错序".into());
                            }
                            submitted = true;
                        }
                        RGFX_EVT_CB_SCHEDULED => continue,
                        RGFX_EVT_CB_COMPLETE => {
                            let done = RgfxCbComplete::read_from_bytes(&reply)
                                .map_err(|_| "完成事件错误")?;
                            if !submitted
                                || done.cb_obj_id != id
                                || done.status != RGFX_CB_OK
                                || done.error_code != 0
                            {
                                return Err(format!(
                                    "命令执行或事件顺序异常 {done:?} 已提交={submitted}"
                                )
                                .into());
                            }
                            let mut pixels = vec![0u8; 0x10000];
                            unsafe {
                                ptr::copy_nonoverlapping(
                                    self.base.add(ring.sq as usize + 0x40000),
                                    pixels.as_mut_ptr(),
                                    pixels.len(),
                                )
                            }
                            if let Some(at) =
                                pixels.iter().position(|&x| x != round as u8 * 17 + i as u8)
                            {
                                return Err(format!(
                                    "队列 {i} 命令 {id} 写入不符 偏移 {at} 值 {}",
                                    pixels[at]
                                )
                                .into());
                            }
                            eprintln!(
                                "队列 {i} 命令 {id} 收到提交与完成事件，65536 字节匹配，GPU {}..{}",
                                done.gpu_start_ns, done.gpu_end_ns
                            );
                            break;
                        }
                        _ => return Err(format!("未知队列事件 {kind}").into()),
                    }
                }
            }
        }
        Ok(())
    }
    pub fn scanout(&mut self, bgra: &[u8]) -> Result<Vec<u8>> {
        let bytes = (self.width * self.height * 4) as usize;
        if bgra.len() != bytes {
            return Err("帧长度错误".into());
        }
        self.update(0, bgra)?;
        self.present()
    }

    pub fn update(&mut self, offset: usize, pixels: &[u8]) -> Result<()> {
        let bytes = (self.width * self.height * 4) as usize;
        if !offset.is_multiple_of(4)
            || !pixels.len().is_multiple_of(4)
            || offset > bytes
            || pixels.len() > bytes - offset
        {
            return Err("更新超出显示区域或像素未对齐".into());
        }
        // 只更新本设备的固定显示区域，前一帧的同步读回已经结束。
        unsafe {
            ptr::copy_nonoverlapping(
                pixels.as_ptr(),
                self.base.add(RGFX_ALLOCATIONS_OFFSET as usize + offset),
                pixels.len(),
            )
        }
        Ok(())
    }

    pub fn present(&mut self) -> Result<Vec<u8>> {
        self.set_scanout()?;
        self.read_scanout()
    }

    fn set_scanout(&mut self) -> Result<()> {
        let offset = RGFX_ALLOCATIONS_OFFSET;
        let cmd = RgfxSetScanout {
            display: 0,
            width: self.width,
            height: self.height,
            stride: self.width * 4,
            offset,
            ..Default::default()
        };
        let reply = self.call(
            RGFX_CMD_SET_SCANOUT,
            &cmd.as_bytes()[size_of::<RgfxMsgHeader>()..],
        )?;
        let done = RgfxComplete::read_from_bytes(&reply).map_err(|_| "无效的 SET_SCANOUT 回复")?;
        if done.header.r#type != RGFX_EVT_COMPLETE || done.status != RGFX_STATUS_OK {
            return Err(format!("SET_SCANOUT 失败 {done:?}").into());
        }
        Ok(())
    }

    fn read_scanout(&mut self) -> Result<Vec<u8>> {
        let bytes = (self.width * self.height * 4) as usize;
        let mut out = vec![0; bytes];
        let (mut w, mut h) = (0, 0);
        let status = unsafe {
            (self.read_display)(self.device, out.as_mut_ptr(), out.len(), &mut w, &mut h)
        };
        if status != 0 || (w, h) != (self.width, self.height) {
            return Err(format!("显示回读失败 {status} {w}x{h}").into());
        }
        Ok(out)
    }
}
