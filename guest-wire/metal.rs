//! RGFX07 的缓冲区、私有纹理和单颜色附件渲染命令校验。
use reims_vgpu_graphics::{
    ops::{self, blit::*, render::*},
    wire::*,
};
use std::collections::{BTreeMap, BTreeSet};
use std::io::{Error, Result};
use zerocopy::FromBytes;

const QUEUE: u64 = (2 << RGFX_CONTEXT_OBJ_ID_SHIFT) + 1;
pub const INPUT: u64 = RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0x20000;
#[cfg(test)]
const OUTPUT: u64 = INPUT + 0x20000;
const END: u64 = INPUT + 0x40000;
const MAX_BUFFERS: usize = 8;
const MAX_TEXTURES: usize = 4;
const DEPTH16: u32 = 250;
const DEPTH32: u32 = 252;

fn depth_format(format: u32) -> bool {
    matches!(format, DEPTH16 | DEPTH32)
}

fn inert_stencil(face: RgfxStencilDescriptor) -> bool {
    face == RgfxStencilDescriptor::default()
        || (face.stencil_compare == 7
            && face.stencil_fail_op == 0
            && face.depth_fail_op == 0
            && face.pass_op == 0)
}

fn texture_bytes(desc: &RgfxTextureDescriptor) -> u64 {
    let bpp = if desc.pixel_format == DEPTH16 { 2 } else { 4 };
    u64::from(desc.width) * u64::from(desc.height) * bpp
}
pub const SURFACE_BYTES: u64 = 16 * 1024 * 1024;

pub const BULK_BYTES: u64 = 1024 * 1024;
const BULK_START: u64 = END + SURFACE_BYTES * MAX_TEXTURES as u64;

pub fn bulk_slot(base: u64, length: u64) -> Option<usize> {
    if length < LIMIT {
        return None;
    }
    bulk_range(base, length)
}

pub fn bulk_range(base: u64, length: u64) -> Option<usize> {
    let offset = base.checked_sub(BULK_START)?;
    ((1..=BULK_BYTES).contains(&length)
        && offset.is_multiple_of(BULK_BYTES)
        && offset / BULK_BYTES < MAX_BUFFERS as u64)
        .then_some((offset / BULK_BYTES) as usize)
}

// 图层槽和较大的普通缓冲槽使用互不相交的逻辑区间。
pub fn surface_slot(base: u64, length: u64) -> Option<usize> {
    let offset = base.checked_sub(END)?;
    (length > LIMIT
        && length <= SURFACE_BYTES
        && offset.is_multiple_of(SURFACE_BYTES)
        && offset / SURFACE_BYTES < MAX_TEXTURES as u64)
        .then_some((offset / SURFACE_BYTES) as usize)
}

struct Texture {
    create: RgfxTextureCreate,
    initialized: bool,
}

struct SurfaceBinding {
    texture: u64,
    desc: RgfxTextureDescriptor,
    resource: u64,
    buffer: u64,
    size: u64,
    received: u64,
}

pub fn window_range(base: u64, length: u64) -> bool {
    (1..=LIMIT).contains(&length)
        && (INPUT..=END - length).contains(&base)
        && base.is_multiple_of(256)
}

const LIMIT: u64 = 65536;
const PAINT: &[u8] =
    include_bytes!("../reims-vgpu/crates/reims-vgpu-vulkan/metallibs/depth_denormals.metallib");
pub const LIBRARY_BYTES: usize = (size_of::<RgfxLibraryCreate>() + PAINT.len()).next_multiple_of(8);
pub const LIBRARY_LIMIT: usize = 8 * 1024 * 1024;
pub const PIPELINE_BYTES: usize = (size_of::<RgfxRenderPipelineCreate>() + 10).next_multiple_of(8);

#[derive(Default)]
struct SecondQueue {
    id: u64,
    fences: Vec<u64>,
    encoders: u64,
    closed: bool,
}

#[derive(Default)]
struct Draws {
    count: u64,
    loads: bool,
    indexed_count: u64,
    blended: u64,
    strip: Option<(u64, u64)>,
    bindings: Option<Bindings>,
    instances: u64,
    indices: Option<(u64, u64)>,
    raster: Raster,
    depth: Option<ops::RgfxRenderPassDepthAttachment>,
}

#[derive(Default)]
struct Raster {
    state: Option<u64>,
    cull: Option<u64>,
    winding: Option<u64>,
}

#[derive(Default)]
pub struct DepthStats {
    pub attachments: u64,
    pub clears: u64,
    pub stores: u64,
    pub less: u64,
    pub writes: u64,
    pub back: u64,
    pub counter_clockwise: u64,
}

#[derive(Default)]
pub struct Bindings {
    pub pipeline: u64,
    pub vertex: [Option<(u64, u64)>; 8],
    pub reads: BTreeMap<u64, (u64, u64)>,
    pub indexed: Vec<IndexedDraw>,
}

pub struct IndexedDraw {
    pub pipeline: u64,
    pub buffer: u64,
    pub offset: u64,
    pub count: u64,
    pub width: u64,
    pub vertices: Vec<(u64, u64, u32)>,
}

#[derive(Default)]
pub struct Table {
    pub live: bool,
    buffers: Vec<RgfxBufferOverHostMemory>,
    fences: Vec<u64>,
    second: Option<SecondQueue>,
    last: u64,
    pending_commands: BTreeSet<u64>,
    textures: Vec<Texture>,
    views: BTreeMap<u64, RgfxTextureFromBuffer>,
    surfaces: Vec<SurfaceBinding>,
    libraries: BTreeSet<u64>,
    runtime_library: bool,
    pipelines: BTreeMap<u64, u32>,
    vertex_layouts: BTreeMap<u64, [u32; 8]>,
    blended: BTreeSet<u64>,
    samplers: BTreeSet<u64>,
    pub composition_draws: u64,
    pub blended_draws: u64,
    depth_formats: BTreeMap<u64, u32>,
    depth_states: BTreeMap<u64, RgfxDepthStencilCreate>,
    pub depth: DepthStats,
    extra_encoders: u64,
    pub clears: u64,
    pub draws: u64,
    pub strips: u64,
    pub strip_vertices: u64,
    pub strip_starts: u64,
    pub instanced_draws: u64,
    pub instances: u64,
    pub indexed_draws: u64,
    pub index_bytes: u64,
    pub index_count: u64,
    pub empty_commands: u64,
    pub empty_blits: u64,
}

pub const MAX_COMMANDS: u64 = 2048;

pub struct Submission {
    pub id: u64,
    pub bindings: Option<Bindings>,
    pub src: Option<Span>,
    pub dst: Option<Span>,
    pub texture: Option<u64>,
}

pub struct Span {
    pub id: u64,
    pub base: u64,
    pub offset: u32,
    pub len: u32,
}

fn require(ok: bool, msg: &'static str) -> Result<()> {
    if ok { Ok(()) } else { Err(Error::other(msg)) }
}

impl Table {
    pub fn command_limit(&self) -> u64 {
        // 持续连接使用 32 位帧序号，每帧至多八次提交。
        if self.live {
            u64::from(u32::MAX) * 8
        } else {
            MAX_COMMANDS
        }
    }

    fn unique(&self, id: u64) -> Result<()> {
        require(
            id > QUEUE && id >> RGFX_CONTEXT_OBJ_ID_SHIFT == 2 && id > self.last,
            "Metal 对象编号无效或重复",
        )
    }

    // 单队列保持原有的 63 个编号窗口。双队列按两条队列的总配额保留空位，
    // 不能因另一条队列持续提交就忘掉尚未提交的命令。已用编号不会重新进入集合。
    fn note_id(&mut self, id: u64) {
        if id <= self.last {
            self.pending_commands.remove(&id);
            return;
        }
        if self.live && self.last > QUEUE {
            let dual = self.second.is_some();
            let max = if dual { 128 } else { 63 };
            if !dual {
                while self.pending_commands.first().is_some_and(|n| id - n > max) {
                    self.pending_commands.pop_first();
                }
            }
            if id - self.last <= max {
                self.pending_commands.extend(self.last + 1..id);
            }
            while self.pending_commands.len() > max as usize {
                self.pending_commands.pop_first();
            }
        }
        self.last = id;
    }

    fn command_id(&self, id: u64) -> Result<()> {
        if self.live && id < self.last && self.pending_commands.contains(&id) {
            return Ok(());
        }
        self.unique(id)
    }

    pub fn create(&mut self, data: &[u8]) -> Result<Option<RgfxBufferOverHostMemory>> {
        let (h, _) =
            RgfxMsgHeader::read_from_prefix(data).map_err(|_| Error::other("缺少创建头"))?;
        require(h.size as usize == data.len(), "创建长度不符")?;
        match h.r#type {
            RGFX_CMD_SAMPLER_CREATE if self.live => {
                let (s, tail) = RgfxSamplerCreate::read_from_prefix(data)
                    .map_err(|_| Error::other("采样器描述不完整"))?;
                let ext = RgfxSamplerCreateExt::read_from_bytes(tail)
                    .map_err(|_| Error::other("采样器扩展字段异常"))?;
                self.unique(s.obj_id)?;
                let lo = f32::from_bits(s.lod_min_clamp_bits);
                let hi = f32::from_bits(s.lod_max_clamp_bits);
                require(
                    self.fences.len() == 8
                        && self.samplers.len() < 16
                        && s.min_filter <= 1
                        && s.mag_filter <= 1
                        && s.mip_filter <= 2
                        && s.s_address_mode <= 5
                        && s.t_address_mode <= 5
                        && s.r_address_mode <= 5
                        && s.border_color <= 2
                        && s.compare_function <= 7
                        && (1..=16).contains(&s.max_anisotropy)
                        && s.flags <= 7
                        && lo.is_finite()
                        && hi.is_finite()
                        && lo <= hi
                        && ext.reduction_mode == 0
                        && f32::from_bits(ext.lod_bias_bits).is_finite(),
                    "采样器描述超出支持范围",
                )?;
                self.note_id(s.obj_id);
                self.samplers.insert(s.obj_id);
                Ok(None)
            }
            RGFX_CMD_DEPTH_STENCIL_CREATE if self.live => {
                let state = RgfxDepthStencilCreate::read_from_bytes(data)
                    .map_err(|_| Error::other("深度状态长度错误"))?;
                self.unique(state.obj_id)?;
                require(
                    self.fences.len() == 8
                        && state.depth_compare <= 7
                        && state.depth_write_enabled <= 1
                        && inert_stencil(state.front)
                        && inert_stencil(state.back),
                    "深度状态或模板描述不符",
                )?;
                self.depth_states.insert(state.obj_id, state);
                self.note_id(state.obj_id);
                Ok(None)
            }
            RGFX_CMD_ARGUMENT_LAYOUT if self.live && self.runtime_library => {
                let (q, tail) = RgfxArgumentLayoutQuery::read_from_prefix(data)
                    .map_err(|_| Error::other("参数布局查询头不完整"))?;
                self.unique(q.obj_id)?;
                let n = q.name_len as usize;
                require(
                    q.source == RGFX_ARGUMENT_SOURCE_FUNCTION
                        && self.libraries.contains(&q.library_obj_id)
                        && q.buffer_index < 8
                        && q.count == 0
                        && q.descriptors_offset == 0
                        && q.constant_count == 0
                        && q.name_offset as usize == size_of::<RgfxArgumentLayoutQuery>()
                        && (1..=255).contains(&n)
                        && q.constants_offset == q.name_offset + q.name_len
                        && tail.len() == n.next_multiple_of(8)
                        && tail[..n]
                            .iter()
                            .all(|c| c.is_ascii_alphanumeric() || *c == b'_')
                        && tail[n..].iter().all(|c| *c == 0)
                        && (4096..=LIMIT).contains(&q.reply_length)
                        && q.reply_length.is_multiple_of(4096),
                    "不支持的函数参数布局查询",
                )?;
                self.note_id(q.obj_id);
                Ok(None)
            }
            RGFX_CMD_QUEUE_CREATE if self.live => {
                let q = RgfxQueueCreate::read_from_bytes(data)
                    .map_err(|_| Error::other("第二条队列布局错误"))?;
                self.unique(q.obj_id)?;
                require(
                    self.second.is_none()
                        && self.fences.len() == 8
                        && q.submit_offset == RGFX_CONTEXT_ALLOCATIONS_OFFSET
                        && q.complete_offset == RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0x10000
                        && q.submit_data_size == 32768
                        && q.complete_data_size == 16384
                        && q.priority == 0
                        && q.vector == 0,
                    "当前连接不能新建该队列",
                )?;
                self.second = Some(SecondQueue {
                    id: q.obj_id,
                    ..Default::default()
                });
                self.note_id(q.obj_id);
                Ok(None)
            }
            RGFX_CMD_FENCE_CREATE => {
                let f = RgfxObjectCreate::read_from_bytes(data)
                    .map_err(|_| Error::other("无效栅栏"))?;
                self.unique(f.obj_id)?;
                let fences = if let Some(second) = &mut self.second {
                    require(!second.closed && self.fences.len() == 8, "队列已关闭")?;
                    &mut second.fences
                } else {
                    require(self.buffers.is_empty(), "首条队列的栅栏必须先于缓冲区创建")?;
                    &mut self.fences
                };
                require(fences.len() < 8, "队列最多持有八个栅栏")?;
                fences.push(f.obj_id);
                self.note_id(f.obj_id);
                Ok(None)
            }
            RGFX_CMD_BUFFER_OVER_HOST_MEMORY => {
                let b = RgfxBufferOverHostMemory::read_from_bytes(data)
                    .map_err(|_| Error::other("无效缓冲区"))?;
                self.unique(b.obj_id)?;
                let bulk = self.live && bulk_slot(b.region_offset, b.length).is_some();
                require(
                    ((window_range(b.region_offset, b.length)
                        && self
                            .buffers
                            .iter()
                            .filter(|v| v.region_offset < END)
                            .count()
                            < MAX_BUFFERS)
                        || bulk
                        || (self.live && surface_slot(b.region_offset, b.length).is_some()))
                        && (b.options == 0
                            || (self.live && b.options == 16 && (b.length <= LIMIT || bulk)))
                        && b.reserved_34 == 0
                        && self.buffers.iter().all(|other| {
                            other.region_offset + other.length <= b.region_offset
                                || b.region_offset + b.length <= other.region_offset
                        }),
                    "缓冲区布局不符",
                )?;
                self.buffers.push(b);
                self.note_id(b.obj_id);
                Ok(Some(b))
            }
            _ => Err(Error::other("不支持该 Metal 对象")),
        }
    }

    pub fn release(&mut self, id: u64) -> Result<bool> {
        if let Some(second) = &mut self.second {
            if id == second.id {
                require(!second.closed, "队列重复关闭")?;
                second.closed = true;
                return Ok(false);
            }
            if let Some(i) = second.fences.iter().position(|&f| f == id) {
                second.fences.remove(i);
                return Ok(false);
            }
        }
        if self.pipelines.remove(&id).is_some() {
            self.vertex_layouts.remove(&id);
            self.blended.remove(&id);
            self.depth_formats.remove(&id);
            return Ok(false);
        }
        if self.libraries.remove(&id) || self.depth_states.remove(&id).is_some() {
            return Ok(false);
        }
        if self.views.remove(&id).is_some() || self.samplers.remove(&id) {
            return Ok(false);
        }
        if let Some(i) = self.textures.iter().position(|tex| tex.create.obj_id == id) {
            self.textures.swap_remove(i);
            return Ok(false);
        }
        if let Some(i) = self.surfaces.iter().position(|t| t.texture == id) {
            self.surfaces.swap_remove(i);
            return Ok(false);
        }
        if let Some(i) = self.buffers.iter().position(|b| b.obj_id == id) {
            require(
                !self.surfaces.iter().any(|t| t.buffer == id)
                    && !self.views.values().any(|t| t.buffer_obj_id == id),
                "仍有纹理引用该缓冲区",
            )?;
            self.buffers.swap_remove(i);
            return Ok(true);
        }
        let i = self
            .fences
            .iter()
            .position(|&f| f == id)
            .ok_or_else(|| Error::other("未创建或已释放的对象"))?;
        self.fences.remove(i);
        Ok(false)
    }

    pub fn empty(&self) -> bool {
        self.fences.is_empty()
            && self
                .second
                .as_ref()
                .is_none_or(|q| q.closed && q.fences.is_empty())
            && self.buffers.is_empty()
            && self.textures.is_empty()
            && self.views.is_empty()
            && self.samplers.is_empty()
            && self.surfaces.is_empty()
            && self.libraries.is_empty()
            && self.pipelines.is_empty()
            && self.vertex_layouts.is_empty()
            && self.blended.is_empty()
            && self.depth_states.is_empty()
            && self.depth_formats.is_empty()
    }

    pub fn create_library(&mut self, data: &[u8]) -> Result<u64> {
        let (lib, bytes) = RgfxLibraryCreate::read_from_prefix(data)
            .map_err(|_| Error::other("着色器库头截断"))?;
        self.unique(lib.obj_id)?;
        let length =
            usize::try_from(lib.byte_length).map_err(|_| Error::other("着色器长度溢出"))?;
        let (file, pad) = bytes
            .split_at_checked(length)
            .ok_or_else(|| Error::other("着色器数据截断"))?;
        let fixed = data.len() == LIBRARY_BYTES && file == PAINT;
        require(
            ((self.libraries.is_empty() && self.pipelines.is_empty())
                || (self.live && self.runtime_library && !fixed))
                && lib.header.r#type == RGFX_CMD_LIBRARY_CREATE
                && data.len() <= if self.live { LIBRARY_LIMIT } else { 16384 }
                && lib.header.size as usize == data.len()
                && bytes.len() == length.next_multiple_of(8)
                && lib.flags == 0
                && lib.reserved_24 == 0
                && lib.key == [0; 32]
                && pad.iter().all(|&b| b == 0)
                && (fixed || (self.live && valid_metallib(file))),
            "着色器库类型、长度或填充不一致",
        )?;
        self.libraries.insert(lib.obj_id);
        self.runtime_library = !fixed;
        self.note_id(lib.obj_id);
        Ok(lib.obj_id)
    }

    pub fn create_pipeline(&mut self, data: &[u8]) -> Result<u64> {
        let (p, names) = RgfxRenderPipelineCreate::read_from_prefix(data)
            .map_err(|_| Error::other("管线头截断"))?;
        self.unique(p.obj_id)?;
        let lib = p.vertex_library_obj_id;
        require(
            self.libraries.contains(&lib) && self.libraries.contains(&p.fragment_library_obj_id),
            "着色器库未加载或已释放",
        )?;
        require(
            (self.pipelines.is_empty() || (self.live && self.runtime_library))
                && p.header.r#type == RGFX_CMD_RENDER_PIPELINE_CREATE
                && p.header.size as usize == data.len(),
            "管线类型、入口或长度不符",
        )?;
        let mut strides = [0; 8];
        let expected = if self.runtime_library && self.live {
            let (v, f) = (p.vertex_name_len, p.fragment_name_len);
            require(
                (1..=255).contains(&v)
                    && (1..=255).contains(&f)
                    && matches!(p.colors[0].pixel_format, 80 | 81),
                "管线入口长度或颜色格式无效",
            )?;
            let end = (v + f) as usize;
            require(
                names.len() >= end
                    && names[..end]
                        .iter()
                        .all(|c| c.is_ascii_alphanumeric() || *c == b'_'),
                "管线入口名称或填充无效",
            )?;
            let mut desc =
                pipeline_descriptor(p.header, p.obj_id, lib, v, f, p.colors[0].pixel_format);
            desc.fragment_library_obj_id = p.fragment_library_obj_id;
            require(
                p.depth_pixel_format == 0 || depth_format(p.depth_pixel_format),
                "不支持管线的深度格式",
            )?;
            desc.depth_pixel_format = p.depth_pixel_format;
            pipeline_tail(&p, &mut desc, &names[end..], &mut strides)?;
            desc
        } else {
            require(
                data.len() == PIPELINE_BYTES && names == b"coverpaint\0\0\0\0\0\0",
                "固定管线入口错误",
            )?;
            paint_descriptor(p.header, p.obj_id, lib)
        };
        require(p == expected, "绘制管线描述不符")?;
        if strides != [0; 8] {
            self.vertex_layouts.insert(p.obj_id, strides);
        }
        if p.colors[0].blending_enabled == 1 {
            self.blended.insert(p.obj_id);
        }
        self.pipelines.insert(p.obj_id, p.colors[0].pixel_format);
        if p.depth_pixel_format != 0 {
            self.depth_formats.insert(p.obj_id, p.depth_pixel_format);
        }
        self.note_id(p.obj_id);
        Ok(p.obj_id)
    }

    pub fn create_texture(&mut self, data: &[u8]) -> Result<()> {
        if self.live && data.starts_with(&RGFX_CMD_TEXTURE_FROM_BUFFER.to_le_bytes()) {
            return self.import_view(data);
        }
        if self.live && data.starts_with(&RGFX_CMD_TEXTURE_FROM_IOSURFACE.to_le_bytes()) {
            return self.import_surface(data);
        }
        let t =
            RgfxTextureCreate::read_from_bytes(data).map_err(|_| Error::other("纹理描述截断"))?;
        self.unique(t.obj_id)?;
        let addr = RGFX_CONTEXT_VA_BASE + 2 * RGFX_CONTEXT_VA_SPAN;
        let max_side = if self.live { 4096 } else { 128 };
        require(
            (1..=max_side).contains(&t.desc.width) && (1..=max_side).contains(&t.desc.height),
            "纹理尺寸超过当前协议上限",
        )?;
        let depth = self.live && depth_format(t.desc.pixel_format);
        let bytes = texture_bytes(&t.desc);
        let pitch = (u64::from(t.desc.width) * 4).next_multiple_of(256);
        require(
            (if depth {
                bytes
            } else {
                pitch * u64::from(t.desc.height)
            }) <= SURFACE_BYTES
                && (addr..=addr + RGFX_CONTEXT_VA_SPAN - bytes).contains(&t.gpu_address),
            "纹理的回读大小或地址范围无效",
        )?;
        require(
            t.header.r#type == RGFX_CMD_TEXTURE_CREATE
                && t.header.size as usize == data.len()
                && self
                    .textures
                    .iter()
                    .filter(|tex| depth_format(tex.create.desc.pixel_format) == depth)
                    .count()
                    < MAX_TEXTURES
                && !self.surfaces.iter().any(|i| i.resource == t.resource_id)
                && !self.views.values().any(|i| i.resource_id == t.resource_id)
                && self.textures.iter().all(|tex| {
                    let prev = tex.create;
                    let prev_end = prev.gpu_address + texture_bytes(&prev.desc);
                    tex.create.resource_id != t.resource_id
                        && (prev_end <= t.gpu_address || t.gpu_address + bytes <= prev.gpu_address)
                })
                && self.fences.len() == 8
                && (1..=RGFX_RESOURCE_ID_CHUNK).contains(&t.resource_id)
                && t.heap_obj_id == 0
                && t.heap_offset == 0
                && t.gpu_address.is_multiple_of(4096),
            "纹理资源或地址不符",
        )?;
        let expected = RgfxTextureDescriptor {
            pixel_format: if depth {
                t.desc.pixel_format
            } else if self.live && t.desc.pixel_format == 81 {
                81
            } else {
                80
            },
            texture_type: 2,
            width: t.desc.width,
            height: t.desc.height,
            depth: 1,
            mipmap_level_count: 1,
            array_length: 1,
            sample_count: 1,
            usage: if depth && t.desc.usage == 4 { 4 } else { 5 },
            options: 32,
            swizzle: 0x05040302,
            reserved_2c: 0,
        };
        if t.desc != expected {
            return Err(Error::other(format!("私有纹理描述不符，收到 {:?}", t.desc)));
        }
        self.note_id(t.obj_id);
        self.textures.push(Texture {
            create: t,
            initialized: false,
        });
        Ok(())
    }

    fn import_view(&mut self, data: &[u8]) -> Result<()> {
        let t = RgfxTextureFromBuffer::read_from_bytes(data)
            .map_err(|_| Error::other("缓冲区纹理头截断"))?;
        self.unique(t.obj_id)?;
        let d = t.desc;
        let pixel_bytes = match d.pixel_format {
            10 | 12 | 13 | 14 => 1,
            20 | 23 | 24 | 25 | 30 => 2,
            53 | 55 | 70 | 80 => 4,
            65 | 115 => 8,
            125 => 16,
            _ => {
                return Err(Error::other(format!(
                    "未支持的线性纹理格式 {}",
                    d.pixel_format
                )));
            }
        };
        let row = u64::from(d.width) * pixel_bytes;
        require(
            t.header.size as usize == data.len()
                && self.fences.len() == 8
                && self.views.len() < MAX_BUFFERS
                && (1..=RGFX_RESOURCE_ID_CHUNK).contains(&t.resource_id)
                && !self.views.values().any(|v| v.resource_id == t.resource_id)
                && !self
                    .textures
                    .iter()
                    .any(|v| v.create.resource_id == t.resource_id)
                && !self
                    .surfaces
                    .iter()
                    .any(|v| v.resource == t.resource_id || v.buffer == t.buffer_obj_id)
                && (1..=4096).contains(&d.height)
                && ((d.texture_type == 2 && (1..=4096).contains(&d.width))
                    || (d.texture_type == 9 && d.height == 1 && (1..=65536).contains(&d.width)))
                && d.depth == 1
                && d.mipmap_level_count == 1
                && d.array_length == 1
                && d.sample_count == 1
                && d.reserved_2c == 0
                && d.swizzle == 0x05040302
                && d.options == 16
                && matches!(d.usage, 0..=3)
                && t.offset.is_multiple_of(256)
                && (row..=BULK_BYTES).contains(&t.bytes_per_row)
                && t.bytes_per_row.is_multiple_of(256),
            "缓冲区纹理资源、描述或对齐无效",
        )?;
        let bytes = t.bytes_per_row * u64::from(d.height - 1) + row;
        require(
            self.buffers.iter().any(|b| {
                b.obj_id == t.buffer_obj_id
                    && b.options == 16
                    && t.offset <= b.length
                    && bytes <= b.length - t.offset
            }),
            "缓冲区纹理超出托管存储",
        )?;
        self.note_id(t.obj_id);
        self.views.insert(t.obj_id, t);
        Ok(())
    }

    fn import_surface(&mut self, data: &[u8]) -> Result<()> {
        let (m, tail) = RgfxTextureFromIOSurface::read_from_prefix(data)
            .map_err(|_| Error::other("表面输入头截断"))?;
        let facts = RgfxSurfaceFacts::read_from_bytes(tail)
            .map_err(|_| Error::other("表面输入属性尺寸不符"))?;
        self.unique(m.obj_id)?;
        let (width, height) = (m.desc.width, m.desc.height);
        require(
            (1..=4096).contains(&width) && (1..=4096).contains(&height),
            "表面输入尺寸无效",
        )?;
        let pitch = (u64::from(width) * 4).next_multiple_of(256);
        let size = pitch * u64::from(height);
        require(
            self.live
                && m.header.r#type == RGFX_CMD_TEXTURE_FROM_IOSURFACE
                && m.header.size as usize == data.len()
                && m.iosurface_id != 0
                && m.plane == 0
                && m.offset == 0
                && m.bytes_per_row == pitch
                && size <= SURFACE_BYTES
                && m.writers_offset == RGFX_SURFACE_NO_WRITERS
                && self.fences.len() == 8
                && self.surfaces.len() < MAX_TEXTURES
                && (1..=RGFX_RESOURCE_ID_CHUNK).contains(&m.resource_id)
                && !self.views.values().any(|v| v.resource_id == m.resource_id)
                && !self
                    .textures
                    .iter()
                    .any(|t| t.create.resource_id == m.resource_id)
                && !self
                    .surfaces
                    .iter()
                    .any(|t| t.resource == m.resource_id || t.buffer == m.buffer_obj_id)
                && self
                    .buffers
                    .iter()
                    .any(|b| b.obj_id == m.buffer_obj_id && b.length == size && b.options == 0),
            "共享表面的对象、跨度或缓冲区不符",
        )?;
        let expected = RgfxTextureDescriptor {
            pixel_format: m.desc.pixel_format,
            texture_type: 2,
            width,
            height,
            depth: 1,
            mipmap_level_count: 1,
            array_length: 1,
            sample_count: 1,
            usage: m.desc.usage,
            options: 0,
            swizzle: 0x05040302,
            reserved_2c: 0,
        };
        require(
            matches!(m.desc.pixel_format, 80 | 81)
                && matches!(m.desc.usage, 1 | 4)
                && m.desc == expected
                && facts
                    == RgfxSurfaceFacts {
                        surface_pixel_format: 0x42475241,
                        width,
                        height,
                        ..Default::default()
                    },
            "共享表面要求单平面 BGRA8 及独立的读取或渲染用途",
        )?;
        self.note_id(m.obj_id);
        self.surfaces.push(SurfaceBinding {
            texture: m.obj_id,
            desc: m.desc,
            resource: m.resource_id,
            buffer: m.buffer_obj_id,
            size,
            received: 0,
        });
        Ok(())
    }

    pub fn note_upload(&mut self, buffer: u64, pos: u64, n: u64) -> Result<()> {
        if let Some(t) = self.surfaces.iter_mut().find(|t| t.buffer == buffer) {
            let next = if t.received == t.size { 0 } else { t.received };
            require(
                t.desc.usage == 1 && pos == next && n > 0 && n <= t.size - next,
                "表面输入上传不连续或越界",
            )?;
            t.received = next + n;
        }
        Ok(())
    }

    pub fn note_readback(&mut self, buffer: u64, pos: u64, n: u64) -> Result<()> {
        if let Some(t) = self.surfaces.iter_mut().find(|t| t.buffer == buffer) {
            require(
                t.desc.usage == 4 && pos == 0 && n == t.size && t.received == t.size,
                "只能完整回读本次渲染的表面",
            )?;
            t.received = 0;
        }
        Ok(())
    }

    fn output_span(&mut self, texture: u64) -> Result<Option<Span>> {
        let Some(view) = self.surfaces.iter_mut().find(|t| t.texture == texture) else {
            return Ok(None);
        };
        require(
            view.desc.usage == 4 && view.received == 0,
            "表面不可写或前一帧尚未回读",
        )?;
        let buffer = self
            .buffers
            .iter()
            .find(|b| b.obj_id == view.buffer)
            .ok_or_else(|| Error::other("共享表面的缓冲区已释放"))?;
        view.received = view.size;
        Ok(Some(Span {
            id: view.buffer,
            base: buffer.region_offset,
            offset: 0,
            len: view.size as u32,
        }))
    }

    pub fn color_attachment(&self, id: u64) -> Result<(RgfxTextureDescriptor, bool)> {
        let t = self.texture(id)?;
        Ok((t.create.desc, t.initialized))
    }

    fn texture(&self, id: u64) -> Result<&Texture> {
        self.textures
            .iter()
            .find(|tex| tex.create.obj_id == id && !depth_format(tex.create.desc.pixel_format))
            .ok_or_else(|| Error::other("纹理尚未创建或已释放"))
    }

    fn upload<'a>(&self, body: &'a [u8]) -> Result<(Span, u64, &'a [u8])> {
        let tail = op(body, RGFX_OP_BLIT_COPY_BUFFER_TO_TEXTURE, 112)?;
        let (copy, rest) = RgfxBlitOpCopyBufferToTexture::read_from_prefix(tail)
            .map_err(|_| Error::other("纹理上传不完整"))?;
        let texture = copy.destination_texture_obj_id;
        let current = self.texture(texture)?;
        let width = u64::from(current.create.desc.width);
        let height = u64::from(current.create.desc.height);
        let (w, h) = (copy.source_size_width, copy.source_size_height);
        require(
            (1..=width).contains(&w)
                && (1..=height).contains(&h)
                && copy.destination_origin_x <= width - w
                && copy.destination_origin_y <= height - h
                && (current.initialized || (w, h) == (width, height)),
            "纹理更新越界或首帧不完整",
        )?;
        let pitch = (w * 4).next_multiple_of(256);
        require(
            copy.destination_slice == 0
                && copy.destination_level == 0
                && copy.destination_origin_z == 0
                && copy.source_size_depth == 1
                && copy.source_offset.is_multiple_of(256)
                && copy.source_bytes_per_row == pitch
                && copy.source_bytes_per_image == pitch * h,
            "纹理上传层、步长或对象错误",
        )?;
        Ok((
            self.span(copy.source_buffer_obj_id, copy.source_offset, pitch * h)?,
            texture,
            rest,
        ))
    }

    fn texture_pass<'a>(
        &self,
        body: &'a [u8],
        target: Option<u64>,
    ) -> Result<(Option<Span>, Span, &'a [u8], u64)> {
        require(matches!(body.len(), 136 | 248), "纹理命令长度异常")?;
        let tail = op(
            &body[body.len() - 136..],
            RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER,
            112,
        )?;
        let (read, end) = RgfxBlitOpCopyTextureToBuffer::read_from_prefix(tail)
            .map_err(|_| Error::other("纹理回读不完整"))?;
        let texture = read.source_texture_obj_id;
        let view = self.views.get(&texture);
        let (desc, initialized) = if let Some(t) = view {
            require(
                body.len() == 136
                    && target.is_none()
                    && t.desc.texture_type == 2
                    && matches!(t.desc.pixel_format, 70 | 80)
                    && t.buffer_obj_id != read.destination_buffer_obj_id,
                "缓冲区纹理只允许向独立目标回读整幅四通道图像",
            )?;
            (t.desc, true)
        } else {
            self.color_attachment(texture)?
        };
        require(target.is_none_or(|id| id == texture), "回读与渲染对象不同")?;
        let width = u64::from(desc.width);
        let height = u64::from(desc.height);
        let pitch = (width * 4).next_multiple_of(256);
        let src = if body.len() == 248 {
            let (span, destination, _) = self.upload(body)?;
            require(destination == texture, "上传和读回纹理不一致")?;
            Some(span)
        } else {
            require(initialized || target.is_some(), "禁止读回未初始化的纹理")?;
            None
        };
        require(
            read.destination_offset.is_multiple_of(256)
                && read
                    == RgfxBlitOpCopyTextureToBuffer {
                        source_texture_obj_id: texture,
                        destination_buffer_obj_id: read.destination_buffer_obj_id,
                        destination_offset: read.destination_offset,
                        source_size_width: width,
                        source_size_height: height,
                        source_size_depth: 1,
                        destination_bytes_per_row: pitch,
                        destination_bytes_per_image: pitch * height,
                        ..Default::default()
                    },
            "纹理回读范围不符",
        )?;
        let dst = self.span(
            read.destination_buffer_obj_id,
            read.destination_offset,
            pitch * height,
        )?;
        require(
            src.as_ref().is_none_or(|b| {
                b.id != dst.id || b.offset + b.len <= dst.offset || dst.offset + dst.len <= b.offset
            }),
            "纹理上传和回读区域重叠",
        )?;
        Ok((src, dst, end, texture))
    }

    fn span(&self, id: u64, offset: u64, len: u64) -> Result<Span> {
        require(
            !self.surfaces.iter().any(|t| t.buffer == id),
            "共享表面副本不能用作通用命令缓冲区",
        )?;
        let b = self
            .buffers
            .iter()
            .find(|b| b.obj_id == id)
            .ok_or_else(|| Error::other("访问未绑定的 MTLBuffer"))?;
        require(
            len != 0
                && (offset | len).is_multiple_of(4)
                && offset.checked_add(len).is_some_and(|n| n <= b.length),
            "Metal 缓冲访问越界或未对齐",
        )?;
        Ok(Span {
            id,
            base: b.region_offset,
            offset: offset as u32,
            len: len as u32,
        })
    }

    fn draw<'a>(&self, body: &'a [u8], width: u64, height: u64) -> Result<(&'a [u8], Span)> {
        let ([state], body) = args(body, RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE)?;
        require(
            self.pipelines.contains_key(&state),
            "绘制管线未创建或已释放",
        )?;
        let ([input, offset, slot], mut body) = args(body, RGFX_OP_RENDER_SET_VERTEX_BUFFER)?;
        let span = self.span(input, offset, 1024 + 16)?;
        require(offset.is_multiple_of(256) && slot == 0, "顶点缓冲绑定错误")?;
        let mut split = (0, 0);
        for i in 0..4 {
            let (binding, tail) = args(body, RGFX_OP_RENDER_SET_FRAGMENT_BUFFER)?;
            require(
                binding == [input, offset + 256 * (i + 1), 0],
                "片元缓冲绑定错误",
            )?;
            let (rect, tail) = args(tail, RGFX_OP_RENDER_SET_SCISSOR_RECT)?;
            if i == 0 {
                split = (rect[2], rect[3]);
                require(
                    (1..width).contains(&split.0) && (1..height).contains(&split.1),
                    "裁剪分界越界",
                )?;
            }
            let (x, w) = if i & 1 == 0 {
                (0, split.0)
            } else {
                (split.0, width - split.0)
            };
            let (y, h) = if i < 2 {
                (0, split.1)
            } else {
                (split.1, height - split.1)
            };
            require(rect == [x, y, w, h], "四个裁剪区没有完整覆盖目标")?;
            let (tri, tail) = args(tail, RGFX_OP_RENDER_DRAW_PRIMITIVES)?;
            require(tri == [3, 0, 3], "只支持一个覆盖目标的三角形")?;
            body = tail;
        }
        Ok((body, span))
    }

    fn draw_layers<'a>(
        &self,
        body: &'a [u8],
        target: &RgfxTextureDescriptor,
        target_id: u64,
    ) -> Result<(&'a [u8], Draws)> {
        let ([x, y, w, h, z0, z1], mut tail) = args(body, RGFX_OP_RENDER_SET_VIEWPORT)?;
        let width = u64::from(target.width);
        let height = u64::from(target.height);
        require(
            x == 0
                && y == 0
                && f64::from_bits(w) == width as f64
                && f64::from_bits(h) == height as f64
                && z0 == 0
                && f64::from_bits(z1) == 1.0,
            "视口没有覆盖当前附件",
        )?;
        let mut bindings = Bindings::default();
        let mut draws = Draws::default();
        let mut indices = 0;
        let mut bytes = 0;
        let mut fragments = [None; 8];
        let mut scissor = false;
        let mut barrier = false;
        loop {
            let (head, _) = ops::RgfxOpHeader::read_from_prefix(tail)
                .map_err(|_| Error::other("合成绘制缺少结束栅栏"))?;
            match head.tag {
                RGFX_OP_RENDER_UPDATE_FENCE => break,
                RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE => {
                    let ([id], rest) = args(tail, head.tag)?;
                    require(
                        self.pipelines.get(&id) == Some(&target.pixel_format)
                            && !self.depth_formats.contains_key(&id),
                        "合成管线格式或顶点描述不符",
                    )?;
                    bindings.pipeline = id;
                    tail = rest;
                }
                RGFX_OP_RENDER_SET_SCISSOR_RECT => {
                    let ([x, y, w, h], rest) = args(tail, head.tag)?;
                    require(
                        x < width
                            && y < height
                            && w > 0
                            && h > 0
                            && w <= width - x
                            && h <= height - y,
                        "裁剪区域越界",
                    )?;
                    scissor = true;
                    tail = rest;
                }
                RGFX_OP_RENDER_SET_VERTEX_BUFFER | RGFX_OP_RENDER_SET_FRAGMENT_BUFFER => {
                    let ([id, offset, slot], rest) = args(tail, head.tag)?;
                    require(
                        slot < 8
                            && self
                                .buffers
                                .iter()
                                .any(|b| b.obj_id == id && b.options == 16),
                        "合成缓冲未绑定或非托管",
                    )?;
                    self.span(id, offset, 4)?;
                    if head.tag == RGFX_OP_RENDER_SET_VERTEX_BUFFER {
                        bindings.vertex[slot as usize] = Some((id, offset));
                    } else {
                        fragments[slot as usize] = Some((id, offset));
                    }
                    tail = rest;
                }
                RGFX_OP_RENDER_MEMORY_BARRIER_WITH_SCOPE => {
                    let (scope, rest) = args(tail, head.tag)?;
                    require(scope == [4, 2, 2], "合成需要片元阶段的渲染目标屏障")?;
                    barrier = true;
                    tail = rest;
                }
                RGFX_OP_RENDER_SET_VERTEX_BUFFER_OFFSET
                | RGFX_OP_RENDER_SET_FRAGMENT_BUFFER_OFFSET => {
                    let bound = if head.tag == RGFX_OP_RENDER_SET_VERTEX_BUFFER_OFFSET {
                        &mut bindings.vertex
                    } else {
                        &mut fragments
                    };
                    let ([offset, slot], rest) = args(tail, head.tag)?;
                    require(slot < 8, "顶点缓冲槽位错误")?;
                    let (id, _) =
                        bound[slot as usize].ok_or_else(|| Error::other("顶点偏移先于绑定"))?;
                    self.span(id, offset, 4)?;
                    bound[slot as usize] = Some((id, offset));
                    tail = rest;
                }
                RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE => {
                    let ([id, slot], rest) = args(tail, head.tag)?;
                    require(
                        slot < 4
                            && ((id == target_id && barrier && slot == 0)
                                || self.surfaces.iter().any(|t| {
                                    t.texture == id && t.desc.usage == 1 && t.received == t.size
                                })),
                        "合成输入表面尚未同步",
                    )?;
                    tail = rest;
                }
                RGFX_OP_RENDER_SET_FRAGMENT_SAMPLER_STATES => {
                    let ([slot, count, id], rest) = args(tail, head.tag)?;
                    require(
                        slot < 16 && count == 1 && self.samplers.contains(&id),
                        "合成采样器未绑定",
                    )?;
                    tail = rest;
                }
                RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES => {
                    let ([kind, count, ty, buffer, offset], rest) = args(tail, head.tag)?;
                    require(
                        fragments.iter().any(Option::is_some)
                            && scissor
                            && kind == 3
                            && (3..=65535).contains(&count)
                            && count.is_multiple_of(3)
                            && ty <= 1
                            && draws.count < 128,
                        "合成绘制类型或绑定不完整",
                    )?;
                    let layouts = self
                        .vertex_layouts
                        .get(&bindings.pipeline)
                        .ok_or_else(|| Error::other("合成绘制缺少管线"))?;
                    let mut vertices = Vec::new();
                    for (slot, &stride) in layouts.iter().enumerate().filter(|(_, s)| **s != 0) {
                        let (id, base) = bindings.vertex[slot]
                            .ok_or_else(|| Error::other("顶点布局没有对应的缓冲"))?;
                        vertices.push((id, base, stride));
                    }
                    let draw = IndexedDraw {
                        pipeline: bindings.pipeline,
                        buffer,
                        offset,
                        count,
                        width: 2 << ty,
                        vertices,
                    };
                    let size = self.check_indexed_ranges(&draw)?;
                    draws.count += 1;
                    draws.blended += u64::from(self.blended.contains(&draw.pipeline));
                    indices += draw.count;
                    bytes += size;
                    bindings.indexed.push(draw);
                    tail = rest;
                    barrier = false;
                }
                _ => {
                    return Err(Error::other(format!(
                        "合成管线遇到未支持的操作 {}",
                        head.tag
                    )));
                }
            }
        }
        require(draws.count > 0, "合成编码器没有完成绘制")?;
        draws.indexed_count = draws.count;
        draws.indices = Some((indices, bytes));
        draws.bindings = Some(bindings);
        Ok((tail, draws))
    }

    // 这里能证明索引区间和每个顶点槽至少容纳一个元素。实际最大索引由宿主读取后核对。
    fn check_indexed_ranges(&self, draw: &IndexedDraw) -> Result<u64> {
        let size = draw.width * draw.count;
        let fits = |id, offset: u64, length| {
            self.buffers.iter().any(|b| {
                b.obj_id == id
                    && b.options == 16
                    && offset.checked_add(length).is_some_and(|n| n <= b.length)
            })
        };
        require(
            draw.offset.is_multiple_of(draw.width)
                && size <= LIMIT
                && fits(draw.buffer, draw.offset, size),
            "合成索引越界",
        )?;
        require(
            !draw.vertices.is_empty()
                && draw
                    .vertices
                    .iter()
                    .all(|&(id, base, stride)| fits(id, base, u64::from(stride))),
            "合成顶点首元素超出托管缓冲区",
        )?;
        Ok(size)
    }

    fn draw_managed<'a>(&self, body: &'a [u8]) -> Result<(&'a [u8], Draws)> {
        let ([state], mut tail) = args(body, RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE)?;
        let mut bindings = Bindings {
            pipeline: state,
            ..Default::default()
        };
        require(
            self.pipelines.contains_key(&bindings.pipeline)
                && !self.vertex_layouts.contains_key(&bindings.pipeline),
            "绘制管线已释放",
        )?;
        let mut slots = 0u32;
        let mut sampled = 0u32;
        let mut raster = Raster::default();
        loop {
            if tail.starts_with(&RGFX_OP_RENDER_SET_DEPTH_STENCIL_STATE.to_le_bytes()) {
                let ([id], rest) = args(tail, RGFX_OP_RENDER_SET_DEPTH_STENCIL_STATE)?;
                require(
                    id == 0 || self.depth_states.contains_key(&id),
                    "深度状态未创建或已释放",
                )?;
                raster.state = (id != 0).then_some(id);
                tail = rest;
                continue;
            }
            if tail.starts_with(&RGFX_OP_RENDER_SET_CULL_MODE.to_le_bytes()) {
                let ([mode], rest) = args(tail, RGFX_OP_RENDER_SET_CULL_MODE)?;
                require(mode <= 2, "剔除模式错误")?;
                raster.cull = Some(mode);
                tail = rest;
                continue;
            }
            if tail.starts_with(&RGFX_OP_RENDER_SET_FRONT_FACING_WINDING.to_le_bytes()) {
                let ([direction], rest) = args(tail, RGFX_OP_RENDER_SET_FRONT_FACING_WINDING)?;
                require(direction <= 1, "正面绕序错误")?;
                raster.winding = Some(direction);
                tail = rest;
                continue;
            }
            let staged = tail.starts_with(&RGFX_OP_RENDER_USE_RESOURCES_STAGES.to_le_bytes());
            if staged || tail.starts_with(&RGFX_OP_RENDER_USE_RESOURCES.to_le_bytes()) {
                let (header, rest) = ops::RgfxOpHeader::read_from_prefix(tail)
                    .map_err(|_| Error::other("间接资源操作头不完整"))?;
                let (uses, mut refs) = RgfxOpUseResources::read_from_prefix(rest)
                    .map_err(|_| Error::other("间接资源数量不完整"))?;
                let head = if staged { 32 } else { 24 };
                require(
                    self.live
                        && header.flags == 0
                        && (1..=8).contains(&uses.count)
                        && uses.usage == 1
                        && header.len as u64 == head + 16 * uses.count,
                    "间接资源声明错误",
                )?;
                if staged {
                    require(
                        refs.starts_with(&1u64.to_le_bytes()),
                        "仅支持顶点阶段的间接资源",
                    )?;
                    refs = &refs[8..];
                }
                for _ in 0..uses.count {
                    let (r, after) = RgfxResourceBinding::read_from_prefix(refs)
                        .map_err(|_| Error::other("间接资源记录不完整"))?;
                    require(
                        r.kind == ops::RGFX_RESOURCE_KIND_BUFFER && r.reserved_0c == 0,
                        "只支持间接读取缓冲区",
                    )?;
                    let b = self
                        .buffers
                        .iter()
                        .find(|b| b.obj_id == r.obj_id && b.options == 16)
                        .ok_or_else(|| Error::other("间接资源不存在或已释放"))?;
                    let base = RGFX_CONTEXT_VA_BASE + 2 * RGFX_CONTEXT_VA_SPAN;
                    require(
                        (base..=base + RGFX_CONTEXT_VA_SPAN - b.length).contains(&b.gpu_address),
                        "间接缓冲区不在当前设备地址范围内",
                    )?;
                    bindings.reads.insert(r.obj_id, (b.gpu_address, b.length));
                    refs = after;
                }
                tail = refs;
                continue;
            }
            if tail.starts_with(&RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE.to_le_bytes()) {
                let ([id, slot], rest) = args(tail, RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE)?;
                require(
                    slot < MAX_TEXTURES as u64
                        && sampled & (1 << slot) == 0
                        && self
                            .surfaces
                            .iter()
                            .any(|t| t.texture == id && t.desc.usage == 1 && t.received == t.size),
                    "片元输入表面尚未上传、已释放或绑定重复",
                )?;
                sampled |= 1 << slot;
                tail = rest;
                continue;
            }
            if !tail.starts_with(&RGFX_OP_RENDER_SET_VERTEX_BUFFER.to_le_bytes()) {
                break;
            }
            let ([id, offset, slot], rest) = args(tail, RGFX_OP_RENDER_SET_VERTEX_BUFFER)?;
            require(
                slot < 8
                    && slots & (1 << slot) == 0
                    && self
                        .buffers
                        .iter()
                        .any(|b| b.obj_id == id && b.options == 16),
                "托管顶点缓冲或槽位错误",
            )?;
            self.span(id, offset, 4)?;
            slots |= 1 << slot;
            bindings.vertex[slot as usize] = Some((id, offset));
            tail = rest;
        }
        let mut indices = None;
        let (tag, _) = ops::RgfxOpHeader::read_from_prefix(tail)
            .map_err(|_| Error::other("绘制操作不完整"))?;
        let (primitive, first, count, instances, tail) = match tag.tag {
            RGFX_OP_RENDER_DRAW_PRIMITIVES => {
                let ([kind, first, count], tail) = args(tail, tag.tag)?;
                (kind, first, count, 1, tail)
            }
            RGFX_OP_RENDER_DRAW_PRIMITIVES_INSTANCES => {
                let ([kind, first, count, instances], tail) = args(tail, tag.tag)?;
                (kind, first, count, instances, tail)
            }
            RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES
            | RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES_INSTANCES => {
                let (kind, count, ty, id, offset, instances, tail) =
                    if tag.tag == RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES {
                        let ([kind, count, ty, id, offset], tail) = args(tail, tag.tag)?;
                        (kind, count, ty, id, offset, 1, tail)
                    } else {
                        let ([kind, count, ty, id, offset, instances], tail) = args(tail, tag.tag)?;
                        (kind, count, ty, id, offset, instances, tail)
                    };
                let width = match ty {
                    0 => 2u64,
                    1 => 4,
                    _ => return Err(Error::other("未知索引类型")),
                };
                let bytes = count
                    .checked_mul(width)
                    .ok_or_else(|| Error::other("索引长度溢出"))?;
                require(
                    offset.is_multiple_of(width)
                        && self.buffers.iter().any(|b| {
                            b.obj_id == id
                                && b.options == 16
                                && offset.checked_add(bytes).is_some_and(|end| end <= b.length)
                        }),
                    "索引缓冲已释放、未对齐或越界",
                )?;
                indices = Some((count, bytes));
                (kind, 0, count, instances, tail)
            }
            _ => return Err(Error::other("不支持的绘制类型")),
        };
        require(
            (3..=65535).contains(&count)
                && (1..=65535).contains(&instances)
                && first <= 65536 - count
                && ((primitive == 3 && count.is_multiple_of(3)) || primitive == 4),
            "只支持给定顶点范围内的三角形和三角形条带",
        )?;
        Ok((
            tail,
            Draws {
                count: 1,
                strip: (primitive == 4).then_some((first, count)),
                bindings: Some(bindings),
                instances,
                indices,
                raster,
                depth: None,
                ..Default::default()
            },
        ))
    }

    fn record_draws(&mut self, draws: Draws) {
        if let Some(depth) = draws.depth {
            self.depth.attachments += 1;
            self.depth.clears += u64::from(depth.load_action == 2);
            self.depth.stores += u64::from(depth.store_action == 1);
            if let Some(id) = draws.raster.state {
                let state = &self.depth_states[&id];
                self.depth.less += u64::from(state.depth_compare == 1);
                self.depth.writes += u64::from(state.depth_write_enabled == 1);
            }
            self.depth.back += u64::from(draws.raster.cull == Some(2));
            self.depth.counter_clockwise += u64::from(draws.raster.winding == Some(1));
            if let Some(t) = self
                .textures
                .iter_mut()
                .find(|t| t.create.obj_id == depth.texture_obj_id)
            {
                t.initialized = depth.store_action == 1;
            }
        }
        self.draws += draws.count;
        self.composition_draws += draws.indexed_count;
        self.blended_draws += draws.blended;
        if draws.instances > 1 {
            self.instanced_draws += 1;
            self.instances += draws.instances;
        }
        if let Some((count, bytes)) = draws.indices {
            self.indexed_draws += draws.indexed_count.max(1);
            self.index_bytes += bytes;
            self.index_count += count;
        }
        if let Some((first, count)) = draws.strip {
            self.strips += 1;
            self.strip_vertices += count;
            self.strip_starts += first;
        }
    }

    #[cfg(test)]
    fn render<'a>(
        &self,
        ops: &'a [u8],
        encoder: u64,
    ) -> Result<(&'a [u8], Option<Span>, u64, Draws)> {
        self.render_on(ops, encoder, &self.fences)
    }

    fn render_on<'a>(
        &self,
        ops: &'a [u8],
        encoder: u64,
        fences: &[u64],
    ) -> Result<(&'a [u8], Option<Span>, u64, Draws)> {
        let slot = (encoder % 8) as usize;
        let pass = op(ops, ops::RGFX_OP_ENCODER_BEGIN_RENDER, 248)?;
        let (desc, pass) = ops::RgfxRenderPassDesc::read_from_prefix(pass)
            .map_err(|_| Error::other("渲染通道截断"))?;
        let (color, mut tail) = ops::RgfxRenderPassColorAttachment::read_from_prefix(pass)
            .map_err(|_| Error::other("颜色附件截断"))?;
        let tex = color.texture_obj_id;
        let target = if let Some(s) = self.surfaces.iter().find(|s| s.texture == tex) {
            require(s.desc.usage == 4, "不能向输入表面渲染")?;
            s.desc
        } else {
            self.texture(tex)?.create.desc
        };
        // MTKView 可由单张颜色附件推导尺寸。省略的字段必须为零，显式尺寸仍须完全一致。
        let flags = ops::RGFX_PASS_FLAG_RT_SIZE
            | ops::RGFX_PASS_FLAG_RT_ARRAY_LENGTH
            | ops::RGFX_PASS_FLAG_DEFAULT_RASTER_SAMPLE_COUNT;
        let mut expected = ops::RgfxRenderPassDesc {
            color_count: 1,
            flags: if self.live { desc.flags & flags } else { flags },
            ..Default::default()
        };
        if expected.flags & ops::RGFX_PASS_FLAG_RT_SIZE != 0 {
            expected.render_target_width = target.width;
            expected.render_target_height = target.height;
        }
        if expected.flags & ops::RGFX_PASS_FLAG_RT_ARRAY_LENGTH != 0 {
            expected.render_target_array_length = 1;
        }
        if expected.flags & ops::RGFX_PASS_FLAG_DEFAULT_RASTER_SAMPLE_COUNT != 0 {
            expected.default_raster_sample_count = 1;
        }
        let depth = desc.depth;
        let format = if self.live && depth.texture_obj_id != 0 {
            let t = self
                .textures
                .iter()
                .find(|t| t.create.obj_id == depth.texture_obj_id)
                .ok_or_else(|| Error::other("深度纹理未创建或已释放"))?;
            let attachment = t.create.desc;
            require(
                depth_format(attachment.pixel_format)
                    && attachment.width == target.width
                    && attachment.height == target.height
                    && attachment.sample_count == target.sample_count
                    && (depth.load_action == 2 || (depth.load_action == 1 && t.initialized))
                    && depth.store_action <= 1
                    && (0.0..=1.0).contains(&f64::from_bits(depth.clear_depth_bits)),
                "深度附件格式、尺寸或读写动作不符",
            )?;
            expected.depth = ops::RgfxRenderPassDepthAttachment {
                texture_obj_id: depth.texture_obj_id,
                clear_depth_bits: depth.clear_depth_bits,
                load_action: depth.load_action,
                store_action: depth.store_action,
                ..Default::default()
            };
            attachment.pixel_format
        } else {
            0
        };
        require(desc == expected, "渲染目标大小或标志不符")?;
        let loads = color.load_action == 1
            && self.live
            && self.runtime_library
            && self
                .textures
                .iter()
                .any(|t| t.create.obj_id == tex && t.initialized);
        require(
            color
                .clear_color_bits
                .into_iter()
                .all(|bits| (0.0..=1.0).contains(&f64::from_bits(bits)))
                && color
                    == ops::RgfxRenderPassColorAttachment {
                        texture_obj_id: tex,
                        clear_color_bits: color.clear_color_bits,
                        load_action: if loads { 1 } else { 2 },
                        store_action: 1,
                        ..Default::default()
                    },
            "颜色附件、清除值或保留动作错误",
        )?;
        let mut uniforms = None;
        let mut draws = Draws::default();
        for tag in [
            ops::render::RGFX_OP_RENDER_WAIT_FOR_FENCE,
            ops::render::RGFX_OP_RENDER_UPDATE_FENCE,
        ] {
            if encoder < 8 && tag == RGFX_OP_RENDER_WAIT_FOR_FENCE {
                continue;
            }
            if tag == RGFX_OP_RENDER_UPDATE_FENCE
                && self.live
                && self.runtime_library
                && format == 0
                && tail.starts_with(&RGFX_OP_RENDER_SET_VIEWPORT.to_le_bytes())
            {
                (tail, draws) = self.draw_layers(tail, &target, tex)?;
                draws.loads = loads;
            } else if tag == RGFX_OP_RENDER_UPDATE_FENCE
                && tail.starts_with(&RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE.to_le_bytes())
            {
                let ([state], _) = args(tail, RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE)?;
                require(
                    self.pipelines.get(&state) == Some(&target.pixel_format)
                        && self.depth_formats.get(&state).copied().unwrap_or(0) == format,
                    "绘制管线与颜色或深度附件格式不同",
                )?;
                if self.runtime_library {
                    (tail, draws) = self.draw_managed(tail)?;
                } else {
                    let (rest, span) =
                        self.draw(tail, target.width.into(), target.height.into())?;
                    uniforms = Some(span);
                    tail = rest;
                    draws.count = 4;
                }
            }
            let data = op(tail, tag, 24)?;
            require(
                data.get(..8) == Some(fences[slot].to_le_bytes().as_slice())
                    && data.get(8..16) == Some(3u64.to_le_bytes().as_slice()),
                "渲染栅栏编号或阶段错误",
            )?;
            tail = &data[16..];
        }
        require(
            !loads || draws.loads,
            "仅允许已初始化附件参与保留内容的合成",
        )?;
        require(
            format != 0 || draws.raster.state.is_none(),
            "绑定了深度状态却缺少附件",
        )?;
        draws.depth = (format != 0).then_some(depth);
        Ok((op(tail, ops::RGFX_OP_ENCODER_END, 8)?, uniforms, tex, draws))
    }

    pub fn decode(&mut self, seq: u64, cmd: &[u8]) -> Result<Submission> {
        let (head, ops) = ops::RgfxCommandBuffer::read_from_prefix(cmd)
            .map_err(|_| Error::other("命令缓冲截断"))?;
        require(
            (1..=self.command_limit()).contains(&seq)
                && head.header.r#type == RGFX_CMD_COMMAND_BUFFER
                && head.header.seqno == seq
                && head.header.size as usize == cmd.len()
                && head.op_bytes == ops.len() as u64,
            "Metal 命令头错误",
        )?;
        self.command_id(head.cb_obj_id)?;
        // 传输序号跨队列递增。每个队列的八个栅栏则按本队列的编码器数量独立轮转。
        let secondary = head.queue_obj_id != QUEUE;
        let (index, fences) = if secondary {
            let q = self
                .second
                .as_ref()
                .filter(|q| !q.closed && q.id == head.queue_obj_id)
                .ok_or_else(|| Error::other("命令指向未打开的队列"))?;
            (q.encoders, &q.fences)
        } else {
            let other = self.second.as_ref().map_or(0, |q| q.encoders);
            let step = (seq - 1 + self.extra_encoders)
                .checked_sub(other + self.empty_commands)
                .ok_or_else(|| Error::other("命令早于前次提交"))?;
            (step, &self.fences)
        };
        require(fences.len() == 8, "队列栅栏未就绪")?;
        // 没有编码器的命令仍占提交序号，但不会轮转任何一条队列的栅栏。
        if ops.is_empty() && self.live {
            self.note_id(head.cb_obj_id);
            self.empty_commands += 1;
            return Ok(Submission {
                id: head.cb_obj_id,
                bindings: None,
                src: None,
                dst: None,
                texture: None,
            });
        }
        let render = ops.starts_with(&ops::RGFX_OP_ENCODER_BEGIN_RENDER.to_le_bytes());
        let (ops, uniforms, target, mut draws) = if render {
            let (next, constants, id, n) = self.render_on(ops, index, fences)?;
            (next, constants, Some(id), n)
        } else {
            (ops, None, None, Draws::default())
        };
        let bindings = draws.bindings.take();
        if let Some(id) = target
            && ops.is_empty()
        {
            let dst = self.output_span(id)?;
            self.note_id(head.cb_obj_id);
            if let Some(q) = self.second.as_mut().filter(|_| secondary) {
                q.encoders += 1;
            }
            self.clears += u64::from(!draws.loads);
            self.record_draws(draws);
            self.initialized(id);
            return Ok(Submission {
                id: head.cb_obj_id,
                bindings,
                src: uniforms,
                dst,
                texture: Some(id),
            });
        }
        let index = index + u64::from(render);
        let fence = fences[(index % 8) as usize];
        let mut body = op(ops, ops::RGFX_OP_ENCODER_BEGIN_BLIT, 8)?;
        if index >= 8 {
            body = barrier(body, RGFX_OP_BLIT_WAIT_FOR_FENCE, fence)?;
        }
        require(!render || body.len() == 136, "清屏后必须完整读回纹理")?;
        let mut initialized = None;
        let (src, dst, end) = match body.len() {
            24 if self.live && !render => (None, None, body),
            136 if body.starts_with(&RGFX_OP_BLIT_COPY_BUFFER_TO_TEXTURE.to_le_bytes()) => {
                require(!render, "渲染通道尾部不允许额外纹理上传")?;
                let (span, id, end) = self.upload(body)?;
                initialized = Some(id);
                (Some(span), None, end)
            }
            136 | 248 => {
                let (src, dst, end, id) = self.texture_pass(body, target)?;
                initialized = Some(id);
                (src, Some(dst), end)
            }
            64 => {
                let tail = op(body, RGFX_OP_BLIT_FILL_BUFFER, 40)?;
                let (fill, end) = RgfxBlitOpFillBuffer::read_from_prefix(tail)
                    .map_err(|_| Error::other("填充参数不完整"))?;
                require(fill.reserved_19 == [0; 7], "填充保留字段不符")?;
                (
                    None,
                    Some(self.span(fill.buffer_obj_id, fill.range_location, fill.range_length)?),
                    end,
                )
            }
            72 => {
                let tail = op(body, RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER, 48)?;
                let (copy, end) = RgfxBlitOpCopyBufferToBuffer::read_from_prefix(tail)
                    .map_err(|_| Error::other("拷贝参数不完整"))?;
                require(
                    copy.source_buffer_obj_id != copy.destination_buffer_obj_id,
                    "要求两个不同的缓冲区",
                )?;
                let src = self.span(copy.source_buffer_obj_id, copy.source_offset, copy.size)?;
                let dst = self.span(
                    copy.destination_buffer_obj_id,
                    copy.destination_offset,
                    copy.size,
                )?;
                (Some(src), Some(dst), end)
            }
            _ => {
                return Err(Error::other(format!(
                    "不支持的 Metal 操作长度 {}，命令长度 {}",
                    body.len(),
                    cmd.len()
                )));
            }
        };
        let end = barrier(end, RGFX_OP_BLIT_UPDATE_FENCE, fence)?;
        require(
            op(end, ops::RGFX_OP_ENCODER_END, 8)?.is_empty(),
            "操作尾部多余",
        )?;
        self.note_id(head.cb_obj_id);
        self.extra_encoders += u64::from(render);
        if let Some(q) = self.second.as_mut().filter(|_| secondary) {
            q.encoders += 1 + u64::from(render);
        }
        self.clears += u64::from(render && !draws.loads);
        self.empty_blits += u64::from(body.len() == 24);
        self.record_draws(draws);
        if let Some(id) = initialized {
            self.initialized(id);
        }
        Ok(Submission {
            id: head.cb_obj_id,
            bindings,
            src: uniforms.or(src),
            dst,
            texture: initialized,
        })
    }

    fn initialized(&mut self, id: u64) {
        if let Some(texture) = self.textures.iter_mut().find(|t| t.create.obj_id == id) {
            texture.initialized = true;
        }
    }
}

fn valid_metallib(file: &[u8]) -> bool {
    if file.len() < 88 || !file.starts_with(b"MTLB") {
        return false;
    }
    let word = |pos| u64::from_le_bytes(file[pos..pos + 8].try_into().unwrap());
    let size = file.len() as u64;
    word(16) == size
        && (24..88).step_by(16).all(|at| {
            let offset = word(at);
            let length = word(at + 8);
            (offset >= 88 || length == 0)
                && offset.checked_add(length).is_some_and(|end| end <= size)
        })
        && word(80) > 0
}

fn pipeline_tail(
    p: &RgfxRenderPipelineCreate,
    expected: &mut RgfxRenderPipelineCreate,
    mut bytes: &[u8],
    strides: &mut [u32; 8],
) -> Result<()> {
    require(
        p.label_len <= 128
            && p.vertex_constant_count <= 128
            && p.fragment_constant_count <= 128
            && p.vertex_layout_count <= 8
            && p.vertex_attribute_count <= 8,
        "标签、专用常量或顶点布局超过限制",
    )?;
    let (label, tail) = bytes
        .split_at_checked(p.label_len as usize)
        .ok_or_else(|| Error::other("标签截断"))?;
    require(
        std::str::from_utf8(label).is_ok() && !label.contains(&0),
        "标签编码无效",
    )?;
    bytes = tail;
    expected.label_len = p.label_len;
    let mut at = expected.label_offset + p.label_len;
    expected.vertex_constants_offset = at;
    expected.vertex_constant_count = p.vertex_constant_count;
    for (stage, count) in [p.vertex_constant_count, p.fragment_constant_count]
        .into_iter()
        .enumerate()
    {
        if stage == 1 {
            expected.fragment_constants_offset = at;
            expected.fragment_constant_count = count;
        }
        let mut indices = BTreeSet::new();
        for _ in 0..count {
            let (v, tail) = RgfxFunctionConstant::read_from_prefix(bytes)
                .map_err(|_| Error::other("专用常量截断"))?;
            let t = v.data_type as usize;
            let width = match t {
                3..=6 => 4 * (t - 2),
                16..=19 => 2 * (t - 15),
                29..=36 => 4 * (1 + (t - 29) % 4),
                37..=44 => 2 * (1 + (t - 37) % 4),
                45..=56 => 1 + (t - 45) % 4,
                _ => return Err(Error::other(format!("常量类型 {} 未支持", v.data_type))),
            };
            require(
                v.index < 65536
                    && indices.insert(v.index)
                    && v.value[width..].iter().all(|b| *b == 0)
                    && (t < 53 || v.value[..width].iter().all(|b| *b < 2)),
                "常量格式、编号或填充错误",
            )?;
            bytes = tail;
            at += size_of::<RgfxFunctionConstant>() as u32;
        }
    }
    expected.vertex_layout_count = p.vertex_layout_count;
    expected.vertex_layouts_offset = at;
    let mut layouts = BTreeMap::new();
    for _ in 0..p.vertex_layout_count {
        let (l, tail) = RgfxVertexBufferLayout::read_from_prefix(bytes)
            .map_err(|_| Error::other("顶点布局截断"))?;
        require(
            l.buffer_index < 8
                && (1..=256).contains(&l.stride)
                && l.step_function == 1
                && l.step_rate == 1
                && layouts.insert(l.buffer_index, l.stride).is_none(),
            "顶点布局错误",
        )?;
        strides[l.buffer_index as usize] = l.stride;
        bytes = tail;
        at += size_of::<RgfxVertexBufferLayout>() as u32;
    }
    expected.vertex_attribute_count = p.vertex_attribute_count;
    expected.vertex_attributes_offset = at;
    let mut attributes = BTreeSet::new();
    for _ in 0..p.vertex_attribute_count {
        let (a, tail) = RgfxVertexAttribute::read_from_prefix(bytes)
            .map_err(|_| Error::other("顶点属性截断"))?;
        let size = match a.format {
            3 | 6 | 9 | 12 | 28 => 4,
            29 => 8,
            30 => 12,
            31 => 16,
            _ => return Err(Error::other("顶点属性格式未支持")),
        };
        require(
            a.attribute_index < 8
                && attributes.insert(a.attribute_index)
                && layouts
                    .get(&a.buffer_index)
                    .is_some_and(|stride| a.offset.checked_add(size).is_some_and(|n| n <= *stride)),
            "属性布局无效或越过顶点",
        )?;
        bytes = tail;
        at += size_of::<RgfxVertexAttribute>() as u32;
    }
    expected.vertex_linked_offset = at;
    expected.fragment_linked_offset = at;
    require(
        bytes.len() == (at.next_multiple_of(8) - at) as usize && bytes.iter().all(|b| *b == 0),
        "绘制管线尾部填充无效",
    )?;
    if p.colors[0].blending_enabled == 1 {
        expected.colors[0].blending_enabled = 1;
        expected.colors[0].destination_rgb_blend_factor = 5;
        expected.colors[0].destination_alpha_blend_factor = 5;
    }
    Ok(())
}

fn paint_descriptor(header: RgfxMsgHeader, obj_id: u64, library: u64) -> RgfxRenderPipelineCreate {
    pipeline_descriptor(header, obj_id, library, 5, 5, 80)
}

fn pipeline_descriptor(
    header: RgfxMsgHeader,
    obj_id: u64,
    library: u64,
    v: u32,
    f: u32,
    format: u32,
) -> RgfxRenderPipelineCreate {
    let start = size_of::<RgfxRenderPipelineCreate>() as u32;
    let end = start + v + f;
    let mut p = RgfxRenderPipelineCreate {
        header,
        obj_id,
        vertex_library_obj_id: library,
        fragment_library_obj_id: library,
        vertex_name_offset: start,
        vertex_name_len: v,
        fragment_name_offset: start + v,
        fragment_name_len: f,
        label_offset: end,
        vertex_constants_offset: end,
        fragment_constants_offset: end,
        vertex_layouts_offset: end,
        vertex_attributes_offset: end,
        vertex_linked_offset: end,
        fragment_linked_offset: end,
        raster_sample_count: 1,
        color_attachment_count: 1,
        max_vertex_amplification_count: 1,
        flags: RGFX_RENDER_PIPELINE_RASTERIZATION_ENABLED,
        max_tessellation_factor: 16,
        max_vertex_call_stack_depth: 1,
        max_fragment_call_stack_depth: 1,
        ..Default::default()
    };
    p.colors[0] = RgfxColorAttachmentDesc {
        pixel_format: format,
        write_mask: 15,
        source_rgb_blend_factor: 1,
        source_alpha_blend_factor: 1,
        ..Default::default()
    };
    p
}

fn args<const N: usize>(data: &[u8], tag: u16) -> Result<([u64; N], &[u8])> {
    let tail = op(data, tag, 8 + (N * 8) as u32)?;
    <[u64; N]>::read_from_prefix(tail).map_err(|_| Error::other("绘制命令截断"))
}

fn op(data: &[u8], tag: u16, len: u32) -> Result<&[u8]> {
    let (head, tail) =
        ops::RgfxOpHeader::read_from_prefix(data).map_err(|_| Error::other("操作头截断"))?;
    require(
        head.tag == tag && head.len == len && head.flags == 0,
        "Metal 操作类型或长度不符",
    )?;
    Ok(tail)
}

fn barrier(data: &[u8], tag: u16, id: u64) -> Result<&[u8]> {
    let tail = op(data, tag, 16)?;
    require(tail.starts_with(&id.to_le_bytes()), "栅栏编号与编码器不符")?;
    Ok(&tail[8..])
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use zerocopy::IntoBytes;

    fn header<T>(kind: u32, seqno: u64) -> RgfxMsgHeader {
        RgfxMsgHeader {
            r#type: kind,
            seqno,
            size: size_of::<T>() as u32,
        }
    }

    fn append(v: &mut Vec<u8>, tag: u16, data: &[u8]) {
        v.extend_from_slice(
            ops::RgfxOpHeader {
                tag,
                flags: 0,
                len: 8 + data.len() as u32,
            }
            .as_bytes(),
        );
        v.extend_from_slice(data);
    }

    fn texture_table() -> Result<Table> {
        let mut t = Table {
            fences: (1..=8).map(|i| QUEUE + i).collect(),
            last: QUEUE + 8,
            ..Default::default()
        };
        for (id, offset) in [(QUEUE + 9, INPUT), (QUEUE + 10, OUTPUT)] {
            let b = RgfxBufferOverHostMemory {
                header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
                obj_id: id,
                length: LIMIT,
                region_offset: offset,
                ..Default::default()
            };
            t.create(b.as_bytes())?;
        }
        let texture = RgfxTextureCreate {
            header: header::<RgfxTextureCreate>(RGFX_CMD_TEXTURE_CREATE, 0),
            obj_id: QUEUE + 11,
            resource_id: 1,
            gpu_address: RGFX_CONTEXT_VA_BASE + 2 * RGFX_CONTEXT_VA_SPAN + 2 * LIMIT,
            desc: RgfxTextureDescriptor {
                pixel_format: 80,
                texture_type: 2,
                width: 128,
                height: 128,
                depth: 1,
                mipmap_level_count: 1,
                array_length: 1,
                sample_count: 1,
                usage: 5,
                options: 32,
                swizzle: 0x05040302,
                ..Default::default()
            },
            ..Default::default()
        };
        for at in [0, 4, 24, 32, 40, 56, 60, 64, 68, 88, 92] {
            let mut bad = texture.as_bytes().to_vec();
            bad[at] ^= 1;
            assert!(t.create_texture(&bad).is_err());
        }
        t.create_texture(texture.as_bytes())?;
        Ok(t)
    }

    #[test]
    fn wide_readbacks_do_not_consume_small_buffer_slots() -> Result<()> {
        let mut table = Table {
            live: true,
            ..Default::default()
        };
        let buffer = |id, size, offset| RgfxBufferOverHostMemory {
            header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
            obj_id: QUEUE + id,
            region_offset: offset,
            length: size,
            ..Default::default()
        };
        for i in 0u64..8 {
            table.create(buffer(i + 1, 256, INPUT + i * 256).as_bytes())?;
        }
        for i in 0u64..4 {
            table.create(buffer(9 + i, 1048576, END + i * SURFACE_BYTES).as_bytes())?;
        }
        assert!(
            table
                .create(buffer(13, 256, INPUT + 2048).as_bytes())
                .is_err()
        );
        assert_eq!(surface_slot(BULK_START, 1048576), None);
        assert_eq!(bulk_slot(BULK_START, 1048576), Some(0));
        assert!(
            table
                .create(buffer(13, BULK_BYTES + 1, BULK_START).as_bytes())
                .is_err()
        );
        assert!(
            table
                .create(buffer(13, 65537, BULK_START + 256).as_bytes())
                .is_err()
        );
        assert!(
            table
                .create(buffer(13, 65537, BULK_START + 8 * BULK_BYTES).as_bytes())
                .is_err()
        );
        table.release(QUEUE + 9)?;
        table.create(buffer(13, 1048576, END).as_bytes())?;
        for i in 0..8 {
            let mut large = buffer(14 + i, 384000, BULK_START + i * BULK_BYTES);
            large.options = 16;
            table.create(large.as_bytes())?;
        }
        assert_eq!(table.buffers.len(), 20);
        assert!(
            table
                .create(buffer(22, 384000, BULK_START).as_bytes())
                .is_err()
        );
        table.release(QUEUE + 14)?;
        table.create(buffer(22, BULK_BYTES, BULK_START).as_bytes())?;
        assert!(table.span(QUEUE + 22, 0, 4).is_ok());
        assert!(table.span(QUEUE + 22, 4, BULK_BYTES).is_err());
        Ok(())
    }

    #[test]
    fn argument_layout_checks_owner_and_function_name() -> Result<()> {
        let mut table = Table {
            live: true,
            runtime_library: true,
            ..Default::default()
        };
        table.libraries.insert(QUEUE + 1);
        let size = size_of::<RgfxArgumentLayoutQuery>() as u32;
        let q = RgfxArgumentLayoutQuery {
            header: RgfxMsgHeader {
                r#type: RGFX_CMD_ARGUMENT_LAYOUT,
                size: size + 8,
                seqno: 0,
            },
            obj_id: QUEUE + 2,
            library_obj_id: QUEUE + 1,
            reply_length: 4096,
            source: RGFX_ARGUMENT_SOURCE_FUNCTION,
            name_offset: size,
            name_len: 6,
            constants_offset: size + 6,
            ..Default::default()
        };
        let encode = |q: RgfxArgumentLayoutQuery| [q.as_bytes(), b"vertex\0\0"].concat();
        for bad in [
            RgfxArgumentLayoutQuery {
                library_obj_id: QUEUE + 3,
                ..q
            },
            RgfxArgumentLayoutQuery {
                name_len: u32::MAX,
                ..q
            },
            RgfxArgumentLayoutQuery {
                constant_count: 1,
                ..q
            },
            RgfxArgumentLayoutQuery {
                buffer_index: 8,
                ..q
            },
            RgfxArgumentLayoutQuery {
                reply_length: LIMIT + 4096,
                ..q
            },
        ] {
            assert!(table.create(&encode(bad)).is_err());
        }
        table.create(&encode(q))?;
        assert!(table.create(&encode(q)).is_err());
        Ok(())
    }

    #[test]
    fn wide_surface_needs_live_mode_and_nonoverlapping_address() -> Result<()> {
        let mut table = texture_table()?;
        let mut second = table.textures[0].create;
        second.obj_id += 1;
        second.resource_id += 1;
        second.desc.width = 1920;
        second.desc.height = 1080;
        second.gpu_address += LIMIT;
        let mut buffer = RgfxBufferOverHostMemory {
            header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
            obj_id: QUEUE + 13,
            region_offset: END,
            length: 1920 * 1080 * 4,
            ..Default::default()
        };
        assert!(table.create_texture(second.as_bytes()).is_err());
        assert!(table.create(buffer.as_bytes()).is_err());
        table.live = true;
        let mut bad = second;
        bad.desc.width = 4096;
        bad.desc.height = 1025;
        assert!(table.create_texture(bad.as_bytes()).is_err());
        bad = second;
        bad.gpu_address -= 4096;
        assert!(table.create_texture(bad.as_bytes()).is_err());
        table.create_texture(second.as_bytes())?;
        buffer.region_offset += 256;
        assert!(table.create(buffer.as_bytes()).is_err());
        buffer.region_offset = END + SURFACE_BYTES * 4;
        assert!(table.create(buffer.as_bytes()).is_err());
        buffer.region_offset = END + SURFACE_BYTES * 3;
        table.create(buffer.as_bytes())?;
        assert!(table.span(buffer.obj_id, 0, buffer.length).is_ok());
        assert!(table.span(buffer.obj_id, 4, buffer.length).is_err());
        Ok(())
    }

    fn transfers(rect: [u64; 4]) -> Vec<u8> {
        let [x, y, w, h] = rect;
        let mut buf = Vec::new();
        if w != 0 {
            let pitch = (4 * w).next_multiple_of(256);
            let copy = RgfxBlitOpCopyBufferToTexture {
                source_buffer_obj_id: QUEUE + 9,
                destination_texture_obj_id: QUEUE + 11,
                source_bytes_per_row: pitch,
                source_bytes_per_image: pitch * h,
                source_size_width: w,
                source_size_height: h,
                source_size_depth: 1,
                destination_origin_x: x,
                destination_origin_y: y,
                ..Default::default()
            };
            append(
                &mut buf,
                RGFX_OP_BLIT_COPY_BUFFER_TO_TEXTURE,
                copy.as_bytes(),
            );
        }
        let read = RgfxBlitOpCopyTextureToBuffer {
            source_texture_obj_id: QUEUE + 11,
            destination_buffer_obj_id: QUEUE + 10,
            source_size_width: 128,
            source_size_height: 128,
            source_size_depth: 1,
            destination_bytes_per_row: 512,
            destination_bytes_per_image: LIMIT,
            ..Default::default()
        };
        append(
            &mut buf,
            RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER,
            read.as_bytes(),
        );
        append(
            &mut buf,
            RGFX_OP_BLIT_UPDATE_FENCE,
            &(QUEUE + 1).to_le_bytes(),
        );
        append(&mut buf, ops::RGFX_OP_ENCODER_END, &[]);
        buf
    }

    #[test]
    fn managed_view_bounds_identity_and_lifetime() -> Result<()> {
        let mut t = texture_table()?;
        let view = RgfxTextureFromBuffer {
            header: header::<RgfxTextureFromBuffer>(RGFX_CMD_TEXTURE_FROM_BUFFER, 0),
            obj_id: QUEUE + 12,
            resource_id: 2,
            buffer_obj_id: QUEUE + 9,
            offset: 0,
            bytes_per_row: 512,
            desc: RgfxTextureDescriptor {
                usage: 1,
                options: 16,
                ..t.textures[0].create.desc
            },
        };
        assert_eq!(
            size_of::<RgfxTextureCreate>(),
            size_of::<RgfxTextureFromBuffer>()
        );
        assert!(t.create_texture(view.as_bytes()).is_err());
        t.live = true;
        assert!(t.create_texture(view.as_bytes()).is_err());
        t.buffers[0].options = 16;
        for bad in [
            RgfxTextureFromBuffer {
                offset: u64::MAX,
                ..view
            },
            RgfxTextureFromBuffer {
                offset: 256,
                ..view
            },
            RgfxTextureFromBuffer {
                bytes_per_row: 256,
                ..view
            },
            RgfxTextureFromBuffer {
                bytes_per_row: u64::MAX,
                ..view
            },
            RgfxTextureFromBuffer {
                resource_id: 1,
                ..view
            },
            RgfxTextureFromBuffer {
                buffer_obj_id: QUEUE + 70,
                ..view
            },
            RgfxTextureFromBuffer {
                desc: RgfxTextureDescriptor {
                    usage: 4,
                    ..view.desc
                },
                ..view
            },
        ] {
            assert!(t.create_texture(bad.as_bytes()).is_err());
        }
        t.create_texture(view.as_bytes())?;
        assert!(t.create_texture(view.as_bytes()).is_err());
        assert!(t.release(view.buffer_obj_id).is_err());
        let mut op = transfers([0; 4]);
        let start = 8 + std::mem::offset_of!(RgfxBlitOpCopyTextureToBuffer, source_texture_obj_id);
        op[start..start + 8].copy_from_slice(&view.obj_id.to_le_bytes());
        assert!(t.texture_pass(&op, None).is_ok());
        let start =
            8 + std::mem::offset_of!(RgfxBlitOpCopyTextureToBuffer, destination_buffer_obj_id);
        op[start..start + 8].copy_from_slice(&view.buffer_obj_id.to_le_bytes());
        assert!(t.texture_pass(&op, None).is_err());
        assert!(!t.release(view.obj_id)?);
        assert!(t.release(view.buffer_obj_id)?);
        assert!(t.release(view.obj_id).is_err());
        Ok(())
    }

    #[test]
    fn specialized_layout_respects_offsets_and_constant_types() -> Result<()> {
        let head = header::<RgfxRenderPipelineCreate>(RGFX_CMD_RENDER_PIPELINE_CREATE, 0);
        let initial = pipeline_descriptor(head, QUEUE + 13, QUEUE + 12, 2, 2, 80);
        let mut p = initial;
        p.vertex_constant_count = 1;
        p.fragment_constant_count = 1;
        p.vertex_layout_count = 1;
        p.vertex_attribute_count = 1;
        p.colors[0].blending_enabled = 1;
        let mut tail = Vec::new();
        let k = RgfxFunctionConstant {
            index: 3,
            data_type: 52,
            ..Default::default()
        };
        tail.extend_from_slice(k.as_bytes());
        tail.extend_from_slice(k.as_bytes());
        let layout = RgfxVertexBufferLayout {
            buffer_index: 1,
            stride: 48,
            step_rate: 1,
            step_function: 1,
        };
        tail.extend_from_slice(layout.as_bytes());
        let attribute = RgfxVertexAttribute {
            attribute_index: 0,
            buffer_index: 1,
            format: 31,
            offset: 32,
        };
        tail.extend_from_slice(attribute.as_bytes());
        let unpadded = tail.len() + p.label_offset as usize;
        tail.resize(tail.len() + unpadded.next_multiple_of(8) - unpadded, 0);
        let mut desc = initial;
        let mut strides = [0; 8];
        pipeline_tail(&p, &mut desc, &tail, &mut strides)?;
        assert_eq!(strides[1], 48);
        assert_eq!(desc.colors[0].destination_rgb_blend_factor, 5);
        assert_eq!(desc.vertex_linked_offset, unpadded as u32);
        assert_eq!(desc.fragment_constants_offset, p.label_offset + 40);
        for i in [12, 52, 84, 88, 104, 108, 112] {
            let mut bad = tail.clone();
            bad[i] ^= if i == 84 { 0x10 } else { 0x40 };
            let mut test = initial;
            assert!(
                pipeline_tail(&p, &mut test, &bad, &mut [0; 8]).is_err(),
                "{i}"
            );
        }
        for n in 0..tail.len() {
            let mut test = initial;
            assert!(pipeline_tail(&p, &mut test, &tail[..n], &mut [0; 8]).is_err());
        }
        Ok(())
    }

    #[test]
    fn layer_stream_reuses_bindings_and_checks_sampler_lifetime() -> Result<()> {
        let mut table = texture_table()?;
        table.live = true;
        table.runtime_library = true;
        table.buffers[0].options = 16;
        let tex = table.textures[0].create;
        let pipeline = QUEUE + 12;
        let buffer = QUEUE + 9;
        table.pipelines.insert(pipeline, 80);
        table
            .vertex_layouts
            .insert(pipeline, [0, 48, 0, 0, 0, 0, 0, 0]);
        let id = QUEUE + 13;
        let mut sampler = RgfxSamplerCreate {
            header: header::<RgfxSamplerCreate>(RGFX_CMD_SAMPLER_CREATE, 0),
            obj_id: id,
            max_anisotropy: 1,
            flags: 1,
            ..Default::default()
        };
        sampler.header.size += size_of::<RgfxSamplerCreateExt>() as u32;
        let make = |desc: RgfxSamplerCreate| {
            [desc.as_bytes(), RgfxSamplerCreateExt::default().as_bytes()].concat()
        };
        assert!(
            table
                .create(&make(RgfxSamplerCreate {
                    min_filter: 9,
                    ..sampler
                }))
                .is_err()
        );
        assert!(
            table
                .create(&make(RgfxSamplerCreate {
                    lod_min_clamp_bits: f32::NAN.to_bits(),
                    ..sampler
                }))
                .is_err()
        );
        table.create(&make(sampler))?;
        assert!(table.create(&make(sampler)).is_err());
        let build = |slot: u64, scissor: u64, index: u64, offset: u64| {
            let mut v = Vec::new();
            let size = 128f64.to_bits();
            append(
                &mut v,
                RGFX_OP_RENDER_SET_VIEWPORT,
                [0, 0, size, size, 0, 1f64.to_bits()].as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
                pipeline.as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_SET_SCISSOR_RECT,
                [0, 0, scissor, 128].as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_SET_FRAGMENT_SAMPLER_STATES,
                [0, 1, id].as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_SET_FRAGMENT_BUFFER,
                [buffer, 0, 1].as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_SET_VERTEX_BUFFER,
                [buffer, 448, 1].as_bytes(),
            );
            let draw = [3, 6, 0, buffer, index];
            append(
                &mut v,
                RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES,
                draw.as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_SET_VERTEX_BUFFER_OFFSET,
                [offset, slot].as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES,
                draw.as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_UPDATE_FENCE,
                [QUEUE + 1, 3].as_bytes(),
            );
            v
        };
        let valid = build(1, 128, 640, 672);
        let (_, draws) = table.draw_layers(&valid, &tex.desc, tex.obj_id)?;
        assert_eq!(draws.count, 2);
        let indices = draws.bindings.unwrap().indexed;
        assert_eq!(indices[0].vertices, [(buffer, 448, 48)]);
        assert_eq!(indices[1].vertices, [(buffer, 672, 48)]);
        for bad in [
            build(2, 128, 640, 672),
            build(1, 129, 640, 672),
            build(1, 128, LIMIT - 8, 672),
            build(1, 128, 640, LIMIT),
            build(1, 128, 640, LIMIT - 4),
        ] {
            assert!(table.draw_layers(&bad, &tex.desc, tex.obj_id).is_err());
        }
        table.release(id)?;
        assert!(table.draw_layers(&valid, &tex.desc, tex.obj_id).is_err());
        Ok(())
    }

    #[test]
    fn buffers_reuse_only_released_nonoverlapping_ranges() -> Result<()> {
        let mut table = Table::default();
        let buffer = |object, region_offset, length| RgfxBufferOverHostMemory {
            header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
            obj_id: QUEUE + object,
            region_offset,
            length,
            ..Default::default()
        };
        for (offset, length) in [
            (INPUT - 256, 4),
            (INPUT + 1, 4),
            (INPUT, 0),
            (INPUT, LIMIT + 1),
            (END - 256, 257),
            (u64::MAX - 255, 256),
        ] {
            assert!(table.create(buffer(1, offset, length).as_bytes()).is_err());
        }
        table.create(buffer(1, INPUT, 257).as_bytes())?;
        assert!(
            table
                .create(buffer(2, INPUT + 256, 256).as_bytes())
                .is_err()
        );
        assert!(table.span(QUEUE + 1, 256, 4).is_err());
        for i in 2..=8 {
            table.create(buffer(i, INPUT + i * 256, 256).as_bytes())?;
        }
        let replacement = buffer(9, INPUT, 256);
        assert!(table.create(buffer(9, END - 256, 256).as_bytes()).is_err());
        table.release(QUEUE + 1)?;
        table.create(replacement.as_bytes())?;
        assert!(table.span(QUEUE + 1, 0, 4).is_err());
        assert_eq!(table.span(QUEUE + 9, 252, 4)?.base, INPUT);
        table.release(QUEUE + 9)?;
        table.create(buffer(10, END - 256, 256).as_bytes())?;
        Ok(())
    }

    #[test]
    fn texture_initialization_and_replacement_are_independent() -> Result<()> {
        let mut t = texture_table()?;
        let first = t.textures[0].create;
        let mut second = first;
        second.obj_id += 1;
        assert!(t.create_texture(second.as_bytes()).is_err());
        second.resource_id += 1;
        assert!(t.create_texture(second.as_bytes()).is_err());
        second.gpu_address += LIMIT;
        t.create_texture(second.as_bytes())?;
        t.textures[0].initialized = true;
        let mut read = transfers([0; 4]);
        assert!(t.texture_pass(&read, None).is_ok());
        assert!(t.texture_pass(&read, Some(second.obj_id)).is_err());
        read[8..16].copy_from_slice(&second.obj_id.to_le_bytes());
        assert!(t.texture_pass(&read, None).is_err());
        assert!(t.texture_pass(&read, Some(second.obj_id)).is_ok());
        t.release(second.obj_id)?;
        second.obj_id += 1;
        t.create_texture(second.as_bytes())?;
        assert!(t.texture_pass(&read, None).is_err());
        assert!(t.texture(first.obj_id)?.initialized);
        assert!(!t.texture(second.obj_id)?.initialized);
        for i in 2..=3 {
            let mut more = first;
            more.obj_id += i + 1;
            more.resource_id += i;
            more.gpu_address += LIMIT * i;
            t.create_texture(more.as_bytes())?;
        }
        let mut extra = first;
        extra.obj_id += 5;
        extra.resource_id += 4;
        extra.gpu_address += 4 * LIMIT;
        assert!(t.create_texture(extra.as_bytes()).is_err());
        Ok(())
    }

    #[test]
    fn upload_without_readback_can_initialize_only_after_a_valid_end() -> Result<()> {
        let mut t = texture_table()?;
        let target = QUEUE + 11;
        let full = transfers([0, 0, 128, 128]);
        let small = transfers([0, 0, 64, 32]);
        let mut command = fill(9);
        command.truncate(64);
        command.extend(&full[..112]);
        command.extend(&full[224..]);
        command[4..8].copy_from_slice(&200u32.to_le_bytes());
        command[24..32].copy_from_slice(&(QUEUE + 12).to_le_bytes());
        command[32..40].copy_from_slice(&160u64.to_le_bytes());
        assert_eq!(command.len(), 200);
        let mut broken = command.clone();
        broken[192] ^= 1;
        assert!(t.decode(9, &broken).is_err());
        assert!(!t.texture(target)?.initialized);
        let mut partial = command.clone();
        partial[64..176].copy_from_slice(&small[..112]);
        assert!(t.decode(9, &partial).is_err());
        assert!(!t.texture(target)?.initialized);
        let work = t.decode(9, &command)?;
        assert!(work.dst.is_none());
        assert_eq!(work.src.unwrap().len, 65536);
        assert_eq!(work.texture, Some(target));
        assert!(t.texture(target)?.initialized);
        assert!(t.texture_pass(&transfers([0; 4]), None).is_ok());
        Ok(())
    }

    #[test]
    fn texture_requires_full_init_and_valid_ranges() -> Result<()> {
        let mut t = texture_table()?;
        let corner = transfers([127, 127, 1, 1]);
        let read = transfers([0; 4]);
        assert!(t.texture_pass(&corner, None).is_err());
        assert!(t.texture_pass(&read, None).is_err());
        let full = transfers([0, 0, 128, 128]);
        assert_eq!(t.texture_pass(&full, None)?.0.unwrap().len, 65536);
        t.textures[0].initialized = true;
        assert_eq!(t.texture_pass(&corner, None)?.0.unwrap().len, 256);
        assert!(t.texture_pass(&read, None)?.0.is_none());
        for rect in [
            [127, 127, 2, 1],
            [0, u64::MAX, 1, 2],
            [0, 0, 1, 129],
            [0, 0, 128, 0],
        ] {
            assert!(t.texture_pass(&transfers(rect), None).is_err());
        }
        for at in [
            0, 4, 8, 16, 24, 32, 40, 64, 72, 80, 104, 112, 120, 128, 136, 208,
        ] {
            let mut bad = corner.clone();
            bad[at] ^= 1;
            assert!(t.texture_pass(&bad, None).is_err(), "字段 {at}");
        }
        assert!(!t.release(QUEUE + 11)?);
        assert!(t.texture_pass(&full, None).is_err());
        Ok(())
    }

    #[test]
    fn imported_surface_requires_matching_plane_and_contiguous_updates() -> Result<()> {
        let mut table = texture_table()?;
        let (buffer, texture, pipeline) = (QUEUE + 12, QUEUE + 13, QUEUE + 14);
        let pitch = 2048u64;
        let n = pitch * 317;
        let mut input = RgfxTextureFromIOSurface {
            header: header::<RgfxTextureFromIOSurface>(RGFX_CMD_TEXTURE_FROM_IOSURFACE, 0),
            obj_id: texture,
            resource_id: 2,
            buffer_obj_id: buffer,
            bytes_per_row: pitch,
            iosurface_id: 43,
            writers_offset: RGFX_SURFACE_NO_WRITERS,
            desc: RgfxTextureDescriptor {
                pixel_format: 80,
                texture_type: 2,
                width: 511,
                height: 317,
                depth: 1,
                mipmap_level_count: 1,
                array_length: 1,
                sample_count: 1,
                usage: 1,
                swizzle: 0x05040302,
                ..Default::default()
            },
            ..Default::default()
        };
        let facts = RgfxSurfaceFacts {
            surface_pixel_format: 0x42475241,
            width: 511,
            height: 317,
            ..Default::default()
        };
        input.header.size += size_of::<RgfxSurfaceFacts>() as u32;
        let wire = |m: RgfxTextureFromIOSurface, f: RgfxSurfaceFacts| {
            [m.as_bytes(), f.as_bytes()].concat()
        };
        let msg = wire(input, facts);
        assert!(table.create_texture(&msg).is_err());
        table.live = true;
        assert!(table.create_texture(&msg).is_err());
        table.create(
            RgfxBufferOverHostMemory {
                header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
                obj_id: buffer,
                length: n,
                region_offset: END,
                ..Default::default()
            }
            .as_bytes(),
        )?;
        for bad in [
            RgfxTextureFromIOSurface {
                resource_id: 1,
                ..input
            },
            RgfxTextureFromIOSurface { plane: 1, ..input },
            RgfxTextureFromIOSurface { offset: 4, ..input },
            RgfxTextureFromIOSurface {
                writers_offset: 0,
                ..input
            },
            RgfxTextureFromIOSurface {
                bytes_per_row: 2112,
                ..input
            },
            RgfxTextureFromIOSurface {
                iosurface_id: 0,
                ..input
            },
            RgfxTextureFromIOSurface {
                desc: RgfxTextureDescriptor {
                    usage: 5,
                    ..input.desc
                },
                ..input
            },
        ] {
            assert!(table.create_texture(&wire(bad, facts)).is_err());
        }
        for bad in [
            RgfxSurfaceFacts {
                width: 512,
                ..facts
            },
            RgfxSurfaceFacts {
                plane_count: 2,
                ..facts
            },
            RgfxSurfaceFacts {
                surface_pixel_format: 0,
                ..facts
            },
        ] {
            assert!(table.create_texture(&wire(input, bad)).is_err());
        }
        assert!(table.create_texture(&msg[..msg.len() - 1]).is_err());
        table.create_texture(&msg)?;
        assert!(table.release(buffer).is_err());
        assert!(table.span(buffer, 0, 4).is_err());
        let other = RgfxTextureFromIOSurface {
            obj_id: texture + 1,
            resource_id: 3,
            ..input
        };
        assert!(table.create_texture(&wire(other, facts)).is_err());
        table.pipelines.insert(pipeline, 80);
        let sample = |slot: u64, repeat: bool| {
            let mut body = Vec::new();
            append(
                &mut body,
                RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
                pipeline.as_bytes(),
            );
            for _ in 0..=u8::from(repeat) {
                append(
                    &mut body,
                    RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE,
                    [texture, slot].as_bytes(),
                );
            }
            append(
                &mut body,
                RGFX_OP_RENDER_DRAW_PRIMITIVES,
                [3u64, 0, 3].as_bytes(),
            );
            body
        };
        let render = sample(0, false);
        assert!(table.draw_managed(&render).is_err());
        table.note_upload(buffer, 0, 65536)?;
        assert!(table.draw_managed(&render).is_err());
        for (offset, length) in [(0, 4), (65537, 4), (65536, 0), (65536, n), (u64::MAX, 32)] {
            assert!(table.note_upload(buffer, offset, length).is_err());
        }
        table.note_upload(buffer, 65536, n - 65536)?;
        assert!(table.draw_managed(&render)?.0.is_empty());
        assert!(table.draw_managed(&sample(0, true)).is_err());
        assert!(table.draw_managed(&sample(4, false)).is_err());
        table.note_upload(buffer, 0, 4)?;
        assert!(table.draw_managed(&render).is_err());
        table.note_upload(buffer, 4, n - 4)?;
        assert!(table.draw_managed(&render)?.0.is_empty());
        assert!(table.output_span(texture).is_err());
        assert!(table.note_readback(buffer, 0, n).is_err());
        table.release(texture)?;
        assert!(table.draw_managed(&render).is_err());
        assert!(table.release(buffer)?);
        Ok(())
    }

    #[test]
    fn offscreen_target_needs_one_full_read_before_next_write() -> Result<()> {
        let mut table = texture_table()?;
        table.live = true;
        let buffer = QUEUE + 9;
        let texture = QUEUE + 12;
        let mut view = RgfxTextureFromIOSurface {
            header: header::<RgfxTextureFromIOSurface>(RGFX_CMD_TEXTURE_FROM_IOSURFACE, 0),
            obj_id: texture,
            resource_id: 3,
            buffer_obj_id: buffer,
            bytes_per_row: 512,
            iosurface_id: 17,
            writers_offset: RGFX_SURFACE_NO_WRITERS,
            desc: RgfxTextureDescriptor {
                usage: 4,
                options: 0,
                ..table.textures[0].create.desc
            },
            ..Default::default()
        };
        let facts = RgfxSurfaceFacts {
            surface_pixel_format: 0x42475241,
            width: 128,
            height: 128,
            ..Default::default()
        };
        view.header.size += size_of::<RgfxSurfaceFacts>() as u32;
        table.create_texture(&[view.as_bytes(), facts.as_bytes()].concat())?;
        assert!(table.note_upload(buffer, 0, LIMIT).is_err());
        assert!(table.note_readback(buffer, 0, LIMIT).is_err());
        let desc = ops::RgfxRenderPassDesc {
            color_count: 1,
            ..Default::default()
        };
        let color = ops::RgfxRenderPassColorAttachment {
            texture_obj_id: texture,
            load_action: 2,
            store_action: 1,
            ..Default::default()
        };
        let mut pass = Vec::new();
        append(
            &mut pass,
            ops::RGFX_OP_ENCODER_BEGIN_RENDER,
            &[desc.as_bytes(), color.as_bytes()].concat(),
        );
        append(
            &mut pass,
            RGFX_OP_RENDER_UPDATE_FENCE,
            [QUEUE + 1, 3].as_bytes(),
        );
        append(&mut pass, ops::RGFX_OP_ENCODER_END, &[]);
        let mut command = ops::RgfxCommandBuffer {
            header: header::<ops::RgfxCommandBuffer>(RGFX_CMD_COMMAND_BUFFER, 1),
            queue_obj_id: QUEUE,
            cb_obj_id: QUEUE + 13,
            op_bytes: pass.len() as u64,
        };
        command.header.size += pass.len() as u32;
        let packet = table.decode(1, &[command.as_bytes(), &pass].concat())?;
        let dst = packet.dst.unwrap();
        assert_eq!(
            (dst.id, dst.base, dst.offset, dst.len),
            (buffer, INPUT, 0, LIMIT as u32)
        );
        assert!(table.output_span(texture).is_err());
        assert!(table.note_readback(buffer, 4, LIMIT - 4).is_err());
        assert!(table.note_readback(buffer, 0, LIMIT - 1).is_err());
        table.note_readback(buffer, 0, LIMIT)?;
        assert!(table.note_readback(buffer, 0, LIMIT).is_err());
        assert!(table.output_span(texture)?.is_some());
        Ok(())
    }

    #[test]
    fn runtime_metallib_requires_bounded_sections_and_matching_length() {
        assert!(valid_metallib(PAINT));
        for end in [0, 23, 87, PAINT.len() - 1] {
            assert!(!valid_metallib(&PAINT[..end]));
        }
        let mut bad = PAINT.to_vec();
        bad[0] = 0;
        assert!(!valid_metallib(&bad));
        for at in (16..88).step_by(8) {
            let mut bad = PAINT.to_vec();
            bad[at..at + 8].copy_from_slice(&u64::MAX.to_le_bytes());
            assert!(!valid_metallib(&bad), "字段 {at}");
        }
        let mut bad = PAINT.to_vec();
        bad[80..88].fill(0);
        assert!(!valid_metallib(&bad));
    }

    #[test]
    fn indexed_draw_checks_count_type_offset_and_lifetime() -> Result<()> {
        let mut table = texture_table()?;
        table.live = true;
        table.runtime_library = true;
        table.pipelines.insert(QUEUE + 15, 80);
        let index = QUEUE + 9;
        let draw = |n: u64, ty: u64, at: u64, instances: u64| {
            let mut v = Vec::new();
            append(
                &mut v,
                RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
                (QUEUE + 15).as_bytes(),
            );
            append(
                &mut v,
                RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES_INSTANCES,
                [3, n, ty, index, at, instances].as_bytes(),
            );
            v
        };
        assert!(table.draw_managed(&draw(6, 0, 0, 32)).is_err());
        for b in &mut table.buffers {
            b.options = 16;
        }
        for (ty, at, bytes) in [(0, 2, 12), (1, 4, 24)] {
            let (_, work) = table.draw_managed(&draw(6, ty, at, 32))?;
            assert_eq!(work.indices, Some((6, bytes)));
            assert_eq!(work.instances, 32);
            table.record_draws(work);
        }
        assert_eq!(
            (table.indexed_draws, table.index_bytes, table.instances),
            (2, 36, 64)
        );
        for bad in [
            draw(6, 1, 2, 32),
            draw(6, 2, 0, 32),
            draw(6, 0, LIMIT - 4, 32),
            draw(6, 0, u64::MAX - 1, 32),
            draw(u64::MAX, 1, 0, 32),
            draw(6, 0, 0, 0),
            draw(6, 0, 0, 65536),
        ] {
            assert!(table.draw_managed(&bad).is_err());
        }
        table.release(index)?;
        assert!(table.draw_managed(&draw(6, 0, 0, 32)).is_err());
        Ok(())
    }

    #[test]
    fn indirect_buffer_reads_must_be_managed_and_still_live() -> Result<()> {
        let mut table = texture_table()?;
        table.live = true;
        table.runtime_library = true;
        table.pipelines.insert(QUEUE + 15, 80);
        let sample = |usage: u64, kind: u32, resources: u64| {
            let mut body = Vec::new();
            append(
                &mut body,
                RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
                (QUEUE + 15).as_bytes(),
            );
            append(
                &mut body,
                RGFX_OP_RENDER_SET_VERTEX_BUFFER,
                [QUEUE + 9, 0, 0].as_bytes(),
            );
            let entry = RgfxResourceBinding {
                obj_id: QUEUE + 10,
                kind,
                reserved_0c: 0,
            };
            let list = [[resources, usage].as_bytes(), entry.as_bytes()].concat();
            append(&mut body, RGFX_OP_RENDER_USE_RESOURCES, &list);
            append(
                &mut body,
                RGFX_OP_RENDER_DRAW_PRIMITIVES,
                [3u64, 0, 3].as_bytes(),
            );
            body
        };
        let bytes = sample(1, ops::RGFX_RESOURCE_KIND_BUFFER, 1);
        let gpu = RGFX_CONTEXT_VA_BASE + 2 * RGFX_CONTEXT_VA_SPAN;
        table.buffers[0].options = 16;
        assert!(table.draw_managed(&bytes).is_err());
        table.buffers[1].options = 16;
        table.buffers[1].gpu_address = gpu;
        let (_, calls) = table.draw_managed(&bytes)?;
        let bindings = calls.bindings.unwrap();
        assert_eq!(bindings.vertex[0], Some((QUEUE + 9, 0)));
        assert_eq!(bindings.reads[&(QUEUE + 10)].0, gpu);
        for bad in [
            sample(2, 1, 1),
            sample(1, 2, 1),
            sample(1, 1, 2),
            sample(1, 1, u64::MAX),
        ] {
            assert!(table.draw_managed(&bad).is_err());
        }
        table.buffers[1].gpu_address = u64::MAX;
        assert!(table.draw_managed(&bytes).is_err());
        table.release(QUEUE + 10)?;
        assert!(table.draw_managed(&bytes).is_err());
        Ok(())
    }

    #[test]
    fn runtime_pipeline_checks_entry_offsets_padding_and_managed_bindings() -> Result<()> {
        let mut table = texture_table()?;
        table.live = true;
        table.runtime_library = true;
        table.libraries.insert(QUEUE + 12);
        let id = QUEUE + 13;
        let names = b"geometryMaincolorMain";
        let len = (size_of::<RgfxRenderPipelineCreate>() + names.len()).next_multiple_of(8);
        let make = |v, f, format| {
            let p = pipeline_descriptor(
                RgfxMsgHeader {
                    r#type: RGFX_CMD_RENDER_PIPELINE_CREATE,
                    size: len as u32,
                    ..Default::default()
                },
                id,
                QUEUE + 12,
                v,
                f,
                format,
            );
            let mut msg = p.as_bytes().to_vec();
            msg.extend(names);
            msg.resize(len, 0);
            msg
        };
        for msg in [
            make(0, 21, 81),
            make(12, 9, 82),
            make(12, 11, 81),
            make(12, 1, 81),
        ] {
            assert!(table.create_pipeline(&msg).is_err());
        }
        let msg = make(12, 9, 81);
        for at in [32, 40, 48, len - 1] {
            let mut bad = msg.clone();
            bad[at] ^= 1;
            assert!(table.create_pipeline(&bad).is_err());
        }
        table.create_pipeline(&msg)?;
        assert_eq!(table.pipelines.get(&id), Some(&81));
        let draw = |offset: u64, slot: u64, count: u64| {
            let mut body = Vec::new();
            append(
                &mut body,
                RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
                id.as_bytes(),
            );
            append(
                &mut body,
                RGFX_OP_RENDER_SET_VERTEX_BUFFER,
                [QUEUE + 9, 0, 0].as_bytes(),
            );
            append(
                &mut body,
                RGFX_OP_RENDER_SET_VERTEX_BUFFER,
                [QUEUE + 10, offset, slot].as_bytes(),
            );
            append(
                &mut body,
                RGFX_OP_RENDER_DRAW_PRIMITIVES,
                [3, 0, count].as_bytes(),
            );
            body
        };
        let data = draw(0, 1, 3);
        assert!(table.draw_managed(&data).is_err());
        for b in &mut table.buffers {
            b.options = 16;
        }
        assert!(table.draw_managed(&data)?.0.is_empty());
        let primitive = |kind: u64, first: u64, count: u64| {
            let mut bytes = draw(0, 1, count);
            let at = bytes.len() - 24;
            bytes[at..].copy_from_slice([kind, first, count].as_bytes());
            bytes
        };
        let (_, strip) = table.draw_managed(&primitive(4, 1, 4))?;
        assert_eq!(strip.strip, Some((1, 4)));
        assert!(table.draw_managed(&primitive(3, 1, 3)).is_ok());
        for args in [
            (4, 0, 2),
            (4, 65533, 4),
            (4, u64::MAX, 4),
            (4, 1, u64::MAX),
            (3, 0, 4),
            (1, 0, 2),
        ] {
            assert!(
                table
                    .draw_managed(&primitive(args.0, args.1, args.2))
                    .is_err()
            );
        }
        for body in [
            draw(0, 0, 3),
            draw(0, 8, 3),
            draw(LIMIT, 1, 3),
            draw(1, 1, 3),
            draw(0, 1, 2),
            draw(0, 1, 0),
        ] {
            assert!(table.draw_managed(&body).is_err());
        }
        table.release(QUEUE + 10)?;
        assert!(table.draw_managed(&data).is_err());
        Ok(())
    }

    #[test]
    fn live_pipeline_pairs_libraries_and_preserves_existing_states() -> Result<()> {
        let mut t = Table {
            live: true,
            runtime_library: true,
            ..Default::default()
        };
        let a = QUEUE + 1;
        let b = QUEUE + 2;
        let build = |id, fragment, format| {
            let mut p = pipeline_descriptor(
                RgfxMsgHeader {
                    r#type: RGFX_CMD_RENDER_PIPELINE_CREATE,
                    size: PIPELINE_BYTES as u32,
                    ..Default::default()
                },
                id,
                a,
                5,
                5,
                format,
            );
            p.fragment_library_obj_id = fragment;
            let mut msg = p.as_bytes().to_vec();
            msg.extend(b"coverpaint");
            msg.resize(PIPELINE_BYTES, 0);
            msg
        };
        t.libraries.insert(a);
        assert!(t.create_pipeline(&build(b + 1, b, 80)).is_err());
        t.libraries.insert(b);
        t.create_pipeline(&build(b + 1, a, 81))?;
        t.create_pipeline(&build(b + 2, b, 80))?;
        t.release(b)?;
        assert!(t.create_pipeline(&build(b + 3, b, 80)).is_err());
        assert_eq!(t.pipelines[&(b + 1)], 81);
        assert_eq!(t.pipelines[&(b + 2)], 80);
        t.release(b + 1)?;
        assert!(t.create_pipeline(&build(b + 1, a, 81)).is_err());
        t.release(a)?;
        assert!(!t.empty());
        t.release(b + 2)?;
        assert!(t.empty());
        Ok(())
    }

    #[test]
    fn paint_objects_reject_unrelated_bytes_names_and_stale_ids() -> Result<()> {
        let mut t = texture_table()?;
        let lib = RgfxLibraryCreate {
            header: RgfxMsgHeader {
                r#type: RGFX_CMD_LIBRARY_CREATE,
                size: LIBRARY_BYTES as u32,
                ..Default::default()
            },
            obj_id: QUEUE + 12,
            byte_length: PAINT.len() as u64,
            ..Default::default()
        };
        let mut data = lib.as_bytes().to_vec();
        data.extend(PAINT);
        data.resize(LIBRARY_BYTES, 0);
        for pos in [0, 4, 16, 24, 32, 40, 72, 504, LIBRARY_BYTES - 1] {
            let mut bad = data.clone();
            bad[pos] ^= 1;
            assert!(t.create_library(&bad).is_err());
        }
        let id = QUEUE + 13;
        let pipeline = paint_descriptor(
            RgfxMsgHeader {
                r#type: RGFX_CMD_RENDER_PIPELINE_CREATE,
                size: PIPELINE_BYTES as u32,
                ..Default::default()
            },
            id,
            lib.obj_id,
        );
        let mut msg = pipeline.as_bytes().to_vec();
        msg.extend(b"coverpaint");
        msg.resize(PIPELINE_BYTES, 0);
        assert!(t.create_pipeline(&msg).is_err());
        t.create_library(&data)?;
        assert!(t.create_library(&data).is_err());
        for pos in [0, 4, 21, 24, 32, 44, 96, 112, 128, 496, 502, 511] {
            let mut bad = msg.clone();
            bad[pos] ^= 1;
            assert!(t.create_pipeline(&bad).is_err(), "字段 {pos}");
        }
        assert_eq!(t.create_pipeline(&msg)?, id);
        assert!(t.create_pipeline(&msg).is_err());
        t.release(lib.obj_id)?;
        t.release(id)?;
        assert!(t.release(id).is_err());
        assert!(t.create_library(&data).is_err());
        Ok(())
    }

    #[test]
    fn draw_checks_buffers_scissors_and_triangles() -> Result<()> {
        let mut t = texture_table()?;
        let id = QUEUE + 13;
        let input = QUEUE + 9;
        let mut commands = Vec::new();
        append(
            &mut commands,
            RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
            id.as_bytes(),
        );
        append(
            &mut commands,
            RGFX_OP_RENDER_SET_VERTEX_BUFFER,
            [input, 0, 0].as_bytes(),
        );
        for i in 0..4u64 {
            append(
                &mut commands,
                RGFX_OP_RENDER_SET_FRAGMENT_BUFFER,
                [input, (i + 1) * 256, 0].as_bytes(),
            );
            append(
                &mut commands,
                RGFX_OP_RENDER_SET_SCISSOR_RECT,
                [64 * (i % 2), 64 * (i / 2), 64, 64].as_bytes(),
            );
            append(
                &mut commands,
                RGFX_OP_RENDER_DRAW_PRIMITIVES,
                [3u64, 0, 3].as_bytes(),
            );
        }
        assert!(t.draw(&commands, 128, 128).is_err());
        t.pipelines.insert(id, 80);
        let (rest, uniform) = t.draw(&commands, 128, 128)?;
        assert!(rest.is_empty());
        assert_eq!((uniform.id, uniform.offset, uniform.len), (input, 0, 1040));
        for n in 0..commands.len() {
            assert!(t.draw(&commands[..n], 128, 128).is_err());
            let mut bad = commands.clone();
            bad[n] ^= 1;
            assert!(t.draw(&bad, 128, 128).is_err(), "字段 {n}");
        }
        t.release(input)?;
        assert!(t.draw(&commands, 128, 128).is_err());
        Ok(())
    }

    #[test]
    fn live_srgb_clear_derives_size_only_from_bound_attachment() -> Result<()> {
        let mut t = texture_table()?;
        let mut surface = t.textures[0].create;
        surface.obj_id += 1;
        surface.resource_id += 1;
        surface.gpu_address += LIMIT;
        surface.desc.pixel_format = 81;
        assert!(t.create_texture(surface.as_bytes()).is_err());
        t.live = true;
        surface.desc.pixel_format = 82;
        assert!(t.create_texture(surface.as_bytes()).is_err());
        surface.desc.pixel_format = 81;
        surface.desc.width = 512;
        surface.desc.height = 512;
        t.create_texture(surface.as_bytes())?;
        let color = ops::RgfxRenderPassColorAttachment {
            texture_obj_id: surface.obj_id,
            load_action: 2,
            store_action: 1,
            clear_color_bits: [1f64.to_bits(), 0, 0, 1f64.to_bits()],
            ..Default::default()
        };
        let valid = |desc: ops::RgfxRenderPassDesc| {
            let mut body = Vec::new();
            append(
                &mut body,
                ops::RGFX_OP_ENCODER_BEGIN_RENDER,
                &[desc.as_bytes(), color.as_bytes()].concat(),
            );
            append(
                &mut body,
                ops::render::RGFX_OP_RENDER_UPDATE_FENCE,
                [QUEUE + 1, 3].as_bytes(),
            );
            append(&mut body, ops::RGFX_OP_ENCODER_END, &[]);
            t.render(&body, 0).is_ok()
        };
        let mut d = ops::RgfxRenderPassDesc {
            color_count: 1,
            ..Default::default()
        };
        assert!(valid(d));
        d.render_target_width = 512;
        assert!(!valid(d));
        d.flags = ops::RGFX_PASS_FLAG_RT_SIZE;
        assert!(!valid(d));
        d.render_target_height = 511;
        assert!(!valid(d));
        d.render_target_height = 512;
        assert!(valid(d));
        d.flags |= 0x80000000;
        assert!(!valid(d));
        Ok(())
    }

    #[test]
    fn depth_load_requires_store_and_matching_live_attachment() -> Result<()> {
        let mut t = texture_table()?;
        t.live = true;
        t.runtime_library = true;
        let mut depth = t.textures[0].create;
        depth.obj_id += 1;
        depth.resource_id += 1;
        depth.gpu_address += 65536;
        depth.desc.pixel_format = DEPTH16;
        depth.desc.usage = 4;
        t.create_texture(depth.as_bytes())?;
        assert!(t.texture(depth.obj_id).is_err());
        let face = RgfxStencilDescriptor {
            stencil_compare: 7,
            read_mask: u32::MAX,
            write_mask: u32::MAX,
            ..Default::default()
        };
        let state = RgfxDepthStencilCreate {
            header: header::<RgfxDepthStencilCreate>(RGFX_CMD_DEPTH_STENCIL_CREATE, 0),
            obj_id: QUEUE + 13,
            depth_compare: 1,
            depth_write_enabled: 1,
            front: face,
            back: face,
        };
        for invalid in [
            RgfxDepthStencilCreate {
                depth_compare: 8,
                ..state
            },
            RgfxDepthStencilCreate {
                depth_write_enabled: 2,
                ..state
            },
            RgfxDepthStencilCreate {
                front: RgfxStencilDescriptor { pass_op: 1, ..face },
                ..state
            },
        ] {
            assert!(t.create(invalid.as_bytes()).is_err());
        }
        t.create(state.as_bytes())?;
        let pipeline = QUEUE + 14;
        t.pipelines.insert(pipeline, 80);
        let draw = |load, store, clear: f64| {
            let mut pass = Vec::new();
            let desc = ops::RgfxRenderPassDesc {
                color_count: 1,
                depth: ops::RgfxRenderPassDepthAttachment {
                    texture_obj_id: depth.obj_id,
                    load_action: load,
                    store_action: store,
                    clear_depth_bits: clear.to_bits(),
                    ..Default::default()
                },
                ..Default::default()
            };
            let color = ops::RgfxRenderPassColorAttachment {
                texture_obj_id: QUEUE + 11,
                load_action: 2,
                store_action: 1,
                ..Default::default()
            };
            append(
                &mut pass,
                ops::RGFX_OP_ENCODER_BEGIN_RENDER,
                &[desc.as_bytes(), color.as_bytes()].concat(),
            );
            append(
                &mut pass,
                RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
                pipeline.as_bytes(),
            );
            append(
                &mut pass,
                RGFX_OP_RENDER_SET_DEPTH_STENCIL_STATE,
                state.obj_id.as_bytes(),
            );
            append(&mut pass, RGFX_OP_RENDER_SET_CULL_MODE, 2u64.as_bytes());
            append(
                &mut pass,
                RGFX_OP_RENDER_SET_FRONT_FACING_WINDING,
                1u64.as_bytes(),
            );
            append(
                &mut pass,
                RGFX_OP_RENDER_DRAW_PRIMITIVES,
                [3u64, 0, 3].as_bytes(),
            );
            append(
                &mut pass,
                RGFX_OP_RENDER_UPDATE_FENCE,
                [QUEUE + 1, 3].as_bytes(),
            );
            append(&mut pass, ops::RGFX_OP_ENCODER_END, &[]);
            pass
        };
        let clear = draw(2, 1, 1.0);
        let load = draw(1, 0, 1.0);
        assert!(t.render(&clear, 0).is_err());
        t.depth_formats.insert(pipeline, DEPTH32);
        assert!(t.render(&clear, 0).is_err());
        t.depth_formats.insert(pipeline, DEPTH16);
        t.textures[1].create.desc.width += 1;
        assert!(t.render(&clear, 0).is_err());
        t.textures[1].create.desc.width -= 1;
        for bad in [
            &load,
            &draw(0, 1, 0.0),
            &draw(2, 2, 0.0),
            &draw(2, 1, f64::NAN),
        ] {
            assert!(t.render(bad, 0).is_err());
        }
        let pass = t.render(&clear, 0)?.3;
        t.record_draws(pass);
        let pass = t.render(&load, 0)?.3;
        t.record_draws(pass);
        assert!(t.render(&load, 0).is_err());
        assert_eq!(
            (
                t.depth.clears,
                t.depth.stores,
                t.depth.less,
                t.depth.writes,
                t.depth.back,
                t.depth.counter_clockwise
            ),
            (1, 1, 2, 2, 2, 2)
        );
        t.release(state.obj_id)?;
        assert!(t.render(&clear, 0).is_err());
        t.release(depth.obj_id)?;
        t.release(pipeline)?;
        assert!(t.depth_formats.is_empty() && t.depth_states.is_empty());
        Ok(())
    }

    #[test]
    fn render_clear_checks_attachments_and_both_fences() -> Result<()> {
        let mut t = texture_table()?;
        t.textures[0].initialized = true;
        let desc = ops::RgfxRenderPassDesc {
            color_count: 1,
            flags: 7,
            render_target_array_length: 1,
            render_target_width: 128,
            render_target_height: 128,
            default_raster_sample_count: 1,
            ..Default::default()
        };
        let color = ops::RgfxRenderPassColorAttachment {
            texture_obj_id: QUEUE + 11,
            load_action: 2,
            store_action: 1,
            clear_color_bits: [0, 0, 0, 1f64.to_bits()],
            ..Default::default()
        };
        let mut pass = Vec::new();
        append(
            &mut pass,
            ops::RGFX_OP_ENCODER_BEGIN_RENDER,
            &[desc.as_bytes(), color.as_bytes()].concat(),
        );
        for tag in [
            ops::render::RGFX_OP_RENDER_WAIT_FOR_FENCE,
            ops::render::RGFX_OP_RENDER_UPDATE_FENCE,
        ] {
            append(&mut pass, tag, [QUEUE + 1, 3].as_bytes());
        }
        append(&mut pass, ops::RGFX_OP_ENCODER_END, &[]);
        let cold = [&pass[..248], &pass[272..]].concat();
        assert!(t.render(&cold, 0)?.0.is_empty());
        assert!(t.render(&cold, 1).is_err());
        assert!(t.render(&cold, 8).is_err());
        assert!(t.render(&pass, 0).is_err());
        assert!(t.render(&pass, 8)?.0.is_empty());
        assert!(t.render(&pass, 9).is_err());
        for at in [
            0, 8, 12, 20, 160, 168, 208, 212, 248, 256, 264, 272, 280, 288, 296,
        ] {
            let mut bad = pass.clone();
            bad[at] ^= 1;
            assert!(t.render(&bad, 8).is_err(), "字段 {at}");
        }
        pass[176..184].copy_from_slice(&f64::NAN.to_le_bytes());
        assert!(t.render(&pass, 8).is_err());
        Ok(())
    }

    pub(crate) fn fill(seq: u64) -> Vec<u8> {
        let mut ops = Vec::new();
        let fence = (QUEUE + 1 + (seq - 1) % 8).to_le_bytes();
        let mut append = |tag, body: &[u8]| {
            let op = ops::RgfxOpHeader {
                tag,
                flags: 0,
                len: 8 + body.len() as u32,
            };
            ops.extend_from_slice(op.as_bytes());
            ops.extend_from_slice(body);
        };
        append(ops::RGFX_OP_ENCODER_BEGIN_BLIT, &[]);
        if seq > 8 {
            append(RGFX_OP_BLIT_WAIT_FOR_FENCE, &fence);
        }
        append(
            RGFX_OP_BLIT_FILL_BUFFER,
            RgfxBlitOpFillBuffer {
                buffer_obj_id: QUEUE + 9,
                range_length: LIMIT,
                ..Default::default()
            }
            .as_bytes(),
        );
        append(RGFX_OP_BLIT_UPDATE_FENCE, &fence);
        append(ops::RGFX_OP_ENCODER_END, &[]);
        let mut cmd = ops::RgfxCommandBuffer {
            header: header::<ops::RgfxCommandBuffer>(RGFX_CMD_COMMAND_BUFFER, seq),
            queue_obj_id: QUEUE,
            cb_obj_id: QUEUE + 9 + seq,
            op_bytes: ops.len() as u64,
        };
        cmd.header.size += ops.len() as u32;
        [cmd.as_bytes(), &ops].concat()
    }

    #[test]
    fn command_can_precede_a_later_resource_only_once() -> Result<()> {
        for live in [false, true] {
            let mut table = Table {
                live,
                ..Default::default()
            };
            for i in 1..=8 {
                table.create(
                    RgfxObjectCreate {
                        header: header::<RgfxObjectCreate>(RGFX_CMD_FENCE_CREATE, 0),
                        obj_id: QUEUE + i,
                    }
                    .as_bytes(),
                )?;
            }
            for (id, offset) in [(QUEUE + 9, INPUT), (QUEUE + 11, OUTPUT)] {
                table.create(
                    RgfxBufferOverHostMemory {
                        header: header::<RgfxBufferOverHostMemory>(
                            RGFX_CMD_BUFFER_OVER_HOST_MEMORY,
                            0,
                        ),
                        obj_id: id,
                        length: LIMIT,
                        region_offset: offset,
                        ..Default::default()
                    }
                    .as_bytes(),
                )?;
            }
            table.release(QUEUE + 11)?;
            assert!(table.unique(QUEUE + 10).is_err());
            assert!(table.command_id(QUEUE + 9).is_err());
            assert!(table.command_id(QUEUE + 11).is_err());
            assert!(table.command_id(1).is_err());
            assert!(table.decode(1, &fill(1)[..48]).is_err());
            assert_eq!(table.decode(1, &fill(1)).is_ok(), live);
            assert!(table.decode(1, &fill(1)).is_err());
            assert!(table.decode(2, &fill(2)).is_err());
            assert_eq!(table.last, QUEUE + 11);
        }
        let mut table = Table {
            live: true,
            ..Default::default()
        };
        table.note_id(QUEUE + 1);
        table.note_id(QUEUE + 4);
        table.note_id(QUEUE + 65);
        assert!(table.command_id(QUEUE + 2).is_ok());
        table.note_id(QUEUE + 66);
        assert!(table.command_id(QUEUE + 2).is_err());
        assert!(table.command_id(QUEUE + 3).is_ok());
        table.note_id(QUEUE + 130);
        assert!(table.command_id(QUEUE + 3).is_err());
        Ok(())
    }

    #[test]
    fn empty_buffers_and_empty_blits_have_distinct_fence_effects() -> Result<()> {
        let mut table = Table {
            fences: (1..=8).map(|i| QUEUE + i).collect(),
            last: QUEUE + 8,
            ..Default::default()
        };
        let start = |seq: u64| ops::RgfxCommandBuffer {
            header: header::<ops::RgfxCommandBuffer>(RGFX_CMD_COMMAND_BUFFER, seq),
            queue_obj_id: QUEUE,
            cb_obj_id: QUEUE + 8 + seq,
            op_bytes: 0,
        };
        let empty = start(1);
        assert!(table.decode(1, empty.as_bytes()).is_err());
        table.live = true;
        for step in 0..17 {
            let seq = step * 2 + 1;
            let cb = start(seq);
            let packet = table.decode(seq, cb.as_bytes())?;
            assert!(packet.src.is_none() && packet.dst.is_none() && packet.texture.is_none());
            assert!(table.decode(seq, cb.as_bytes()).is_err());
            let mut blit = fill(step + 1);
            let at = if step >= 8 { 64 } else { 48 };
            blit.drain(at..at + 40);
            let mut h = start(seq + 1);
            h.header.size = blit.len() as u32;
            h.op_bytes = (blit.len() - 40) as u64;
            blit[..40].copy_from_slice(h.as_bytes());
            let mut wrong = blit.clone();
            wrong[at + 8] ^= 1;
            assert!(table.decode(seq + 1, &wrong).is_err());
            table.decode(seq + 1, &blit)?;
        }
        assert_eq!((table.empty_commands, table.empty_blits), (17, 17));
        assert_eq!((table.draws, table.clears), (0, 0));
        Ok(())
    }

    #[test]
    fn second_queue_progress_cannot_expire_held_commands() {
        let mut table = Table {
            live: true,
            second: Some(SecondQueue {
                id: QUEUE + 10,
                ..Default::default()
            }),
            last: QUEUE + 18,
            ..Default::default()
        };
        let held = table.last + 1;
        for id in held + 1..held + 4096 {
            table.note_id(id);
            assert!(table.command_id(id).is_err());
        }
        assert!(table.unique(held).is_err());
        assert!(table.command_id(held).is_ok());
        table.note_id(held);
        assert!(table.command_id(held).is_err());
        assert!(table.pending_commands.is_empty());
        for _ in 0..400 {
            table.note_id(table.last + 2);
        }
        assert_eq!(table.pending_commands.len(), 128);
        table.note_id(table.last + 1_000_000);
        assert!(table.command_id(table.last - 1).is_err());
        assert!(table.command_id(held).is_err());
    }

    #[test]
    fn independent_queues_share_buffers_but_not_barrier_slots() -> Result<()> {
        let mut table = Table {
            fences: (1..=8).map(|i| QUEUE + i).collect(),
            last: QUEUE + 8,
            ..Default::default()
        };
        let buffer = RgfxBufferOverHostMemory {
            header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
            obj_id: QUEUE + 9,
            length: LIMIT,
            region_offset: OUTPUT,
            ..Default::default()
        };
        table.create(buffer.as_bytes())?;
        let second = QUEUE + 10;
        let q = RgfxQueueCreate {
            header: header::<RgfxQueueCreate>(RGFX_CMD_QUEUE_CREATE, 0),
            obj_id: second,
            submit_offset: RGFX_CONTEXT_ALLOCATIONS_OFFSET,
            complete_offset: RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0x10000,
            submit_data_size: 32768,
            complete_data_size: 16384,
            ..Default::default()
        };
        assert!(table.create(q.as_bytes()).is_err());
        table.live = true;
        for at in [4, 16, 24, 32, 40, 44, 48, 52] {
            let mut bad = q.as_bytes().to_vec();
            bad[at] ^= 1;
            if at == 16 {
                bad[16..24].copy_from_slice(&buffer.obj_id.to_le_bytes());
            }
            assert!(table.create(&bad).is_err());
        }
        table.create(q.as_bytes())?;
        let third = RgfxQueueCreate {
            obj_id: second + 1,
            ..q
        };
        assert!(table.create(third.as_bytes()).is_err());
        let command = |seq: u64, index: u64, queue: u64| {
            let mut data = fill(index);
            let fence = queue + 1 + (index - 1) % 8;
            data[8..16].copy_from_slice(&seq.to_le_bytes());
            data[16..24].copy_from_slice(&queue.to_le_bytes());
            data[24..32].copy_from_slice(&(second + 8 + seq).to_le_bytes());
            let at = data.len() - 16;
            data[at..at + 8].copy_from_slice(&fence.to_le_bytes());
            if index > 8 {
                data[56..64].copy_from_slice(&fence.to_le_bytes());
            }
            data
        };
        for i in 1..=8 {
            assert!(table.decode(1, &command(1, 1, second)).is_err());
            let fence = RgfxObjectCreate {
                header: header::<RgfxObjectCreate>(RGFX_CMD_FENCE_CREATE, 0),
                obj_id: second + i,
            };
            table.create(fence.as_bytes())?;
        }
        for seq in 1u64..=48 {
            let queue = if seq % 2 == 1 { second } else { QUEUE };
            let index = seq.div_ceil(2);
            let cmd = command(seq, index, queue);
            let mut wrong = cmd.clone();
            let other = if queue == second { QUEUE } else { second };
            wrong[16..24].copy_from_slice(&other.to_le_bytes());
            assert!(table.decode(seq, &wrong).is_err());
            assert!(
                table
                    .decode(seq, &command(seq, index, third.obj_id))
                    .is_err()
            );
            assert_eq!(table.decode(seq, &cmd)?.dst.unwrap().id, buffer.obj_id);
        }
        assert!(!table.release(second)?);
        assert!(table.release(second).is_err());
        assert!(table.decode(49, &command(49, 25, second)).is_err());
        assert!(table.release(buffer.obj_id)?);
        for i in 1..=8 {
            assert!(!table.release(QUEUE + i)?);
            assert!(!table.empty());
            assert!(!table.release(second + i)?);
        }
        assert!(table.empty());
        Ok(())
    }

    #[test]
    fn validates_fence_rotation_and_object_lifetime() -> Result<()> {
        let mut table = Table::default();
        for i in 1..=8 {
            let fence = RgfxObjectCreate {
                header: header::<RgfxObjectCreate>(RGFX_CMD_FENCE_CREATE, 0),
                obj_id: QUEUE + i,
            };
            assert!(table.create(fence.as_bytes())?.is_none());
            assert!(table.create(fence.as_bytes()).is_err());
        }
        let buffer = RgfxBufferOverHostMemory {
            header: header::<RgfxBufferOverHostMemory>(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, 0),
            obj_id: QUEUE + 9,
            length: LIMIT,
            region_offset: OUTPUT,
            ..Default::default()
        };
        assert!(table.create(buffer.as_bytes())?.is_some());
        assert!(table.span(QUEUE + 9, u64::MAX - 3, 8).is_err());
        assert!(table.span(QUEUE + 9, 1, 64).is_err());
        for i in 1..=17 {
            let cmd = fill(i);
            for at in [4, 8, 16, 32, 40, cmd.len() - 16, cmd.len() - 8] {
                let mut bad = cmd.clone();
                bad[at] ^= 1;
                assert!(table.decode(i, &bad).is_err());
            }
            if i > 8 {
                let mut bad = cmd.clone();
                bad[56] ^= 1;
                assert!(table.decode(i, &bad).is_err());
            }
            let packet = table.decode(i, &cmd)?;
            let src = packet.src;
            let dst = packet.dst.unwrap();
            assert!(src.is_none());
            assert_eq!((dst.base, dst.len), (OUTPUT, LIMIT as u32));
            assert!(table.decode(i, &cmd).is_err());
        }
        assert!(table.decode(MAX_COMMANDS, &fill(MAX_COMMANDS)).is_ok());
        let next = MAX_COMMANDS + 1;
        assert!(table.decode(next, &fill(next)).is_err());
        table.live = true;
        assert!(table.decode(next, &fill(next)).is_ok());
        assert!(table.decode(next, &fill(next)).is_err());
        let last = table.command_limit();
        assert!(table.decode(last + 1, &fill(last + 1)).is_err());
        assert!(table.release(QUEUE + 9)?);
        assert!(table.release(QUEUE + 9).is_err());
        assert!(table.decode(18, &fill(18)).is_err());
        for i in 1..=8 {
            assert!(!table.release(QUEUE + i)?);
        }
        assert!(table.empty());
        Ok(())
    }
}
