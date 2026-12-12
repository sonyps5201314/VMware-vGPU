use super::*;
#[path = "../../guest-wire/draw.rs"]
pub(super) mod draw;
use draw::*;
const LIBRARY: u64 = PIPELINE - 1;

#[cfg(test)]
#[path = "render_checks.rs"]
mod checks;

static METAL: &[u8] =
    include_bytes!("../../reims-vgpu/crates/reims-vgpu-vulkan/metallibs/depth_denormals.metallib");
const TEX_LIB: u64 = SOURCE + 1;
const LIB_OFFSET: u64 = RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0xe0000;
const STAGING_OFFSET: u64 = RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0xc0000;
const PRESENT: &[u8] =
    include_bytes!("../../reims-vgpu/crates/reims-vgpu-vulkan/metallibs/shaders.metallib");
const UNIFORM_OFFSET: u64 = RGFX_CONTEXT_ALLOCATIONS_OFFSET + 0x60000;

impl Native {
    pub(super) fn setup_render(&mut self) -> Result<()> {
        let grant = RgfxBlockGrant {
            context: 2,
            offset: UNIFORM_OFFSET,
            size: 0x10000,
            ..Default::default()
        };
        self.control_post(RGFX_CMD_BLOCK_GRANT, &grant.as_bytes()[16..])?;
        let buffer = RgfxBufferOverHostMemory {
            obj_id: UNIFORMS,
            region_offset: UNIFORM_OFFSET,
            length: 0x10000,
            ..Default::default()
        };
        self.control_post(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, &buffer.as_bytes()[16..])?;
        let ids = RgfxResourceIdChunk {
            context: 2,
            chunk: 7,
            ..Default::default()
        };
        self.control_post(RGFX_CMD_RESOURCE_ID_CHUNK, &ids.as_bytes()[16..])?;
        let texture = RgfxTextureCreate {
            obj_id: TARGET,
            resource_id: 1 + 7 * RGFX_RESOURCE_ID_CHUNK,
            desc: RgfxTextureDescriptor {
                pixel_format: 80,
                texture_type: 2,
                width: SIDE as u32,
                height: SIDE as u32,
                depth: 1,
                mipmap_level_count: 1,
                array_length: 1,
                sample_count: 1,
                usage: 5,
                options: 0x20,
                ..Default::default()
            },
            ..Default::default()
        };
        self.control_post(RGFX_CMD_TEXTURE_CREATE, &texture.as_bytes()[16..])?;

        let library = RgfxLibraryCreate {
            obj_id: LIBRARY,
            byte_length: METAL.len() as u64,
            ..Default::default()
        };
        let mut request = library.as_bytes()[16..].to_vec();
        request.extend_from_slice(METAL);
        request.resize(request.len().next_multiple_of(8), 0);
        let reply = self.call(RGFX_CMD_LIBRARY_CREATE, &request)?;
        let done = RgfxComplete::read_from_bytes(&reply).map_err(|_| "Metal 库回复无效")?;
        if done.header.r#type != RGFX_EVT_COMPLETE || done.status != RGFX_STATUS_OK {
            return Err(format!("加载 Metal 库失败 {done:?}").into());
        }
        self.make_pipeline(PIPELINE, LIBRARY, "cover", "paint")
    }

    fn make_pipeline(&mut self, obj_id: u64, lib: u64, vs: &str, fs: &str) -> Result<()> {
        let start = size_of::<RgfxRenderPipelineCreate>() as u32;
        let mut pipeline = RgfxRenderPipelineCreate {
            obj_id,
            vertex_library_obj_id: lib,
            fragment_library_obj_id: lib,
            vertex_name_offset: start,
            vertex_name_len: vs.len() as u32,
            fragment_name_offset: start + vs.len() as u32,
            fragment_name_len: fs.len() as u32,
            raster_sample_count: 1,
            max_vertex_amplification_count: 1,
            flags: RGFX_RENDER_PIPELINE_RASTERIZATION_ENABLED,
            color_attachment_count: 1,
            ..Default::default()
        };
        pipeline.colors[0].pixel_format = 80;
        pipeline.colors[0].write_mask = 0xf;
        let mut request = pipeline.as_bytes()[16..].to_vec();
        request.extend_from_slice(vs.as_bytes());
        request.extend_from_slice(fs.as_bytes());
        request.resize(request.len().next_multiple_of(8), 0);
        let reply = self.call(RGFX_CMD_RENDER_PIPELINE_CREATE, &request)?;
        let info =
            RgfxPipelineReflection::read_from_bytes(&reply).map_err(|_| "图形管线回复无效")?;
        if info.header.r#type != RGFX_EVT_PIPELINE_REFLECTION
            || info.obj_id != obj_id
            || info.status != RGFX_PIPELINE_OK
        {
            return Err(format!("图形管线创建失败 {info:?}").into());
        }
        eprintln!("Reims 图形管线已就绪 {vs} + {fs}");
        Ok(())
    }

    pub(super) fn setup_texture(&mut self) -> Result<()> {
        for offset in [LIB_OFFSET, STAGING_OFFSET] {
            let grant = RgfxBlockGrant {
                context: 2,
                offset,
                size: 0x10000,
                ..Default::default()
            };
            self.control_post(RGFX_CMD_BLOCK_GRANT, &grant.as_bytes()[16..])?;
        }
        let buffer = RgfxBufferOverHostMemory {
            obj_id: STAGING,
            region_offset: STAGING_OFFSET,
            length: 0x10000,
            ..Default::default()
        };
        self.control_post(RGFX_CMD_BUFFER_OVER_HOST_MEMORY, &buffer.as_bytes()[16..])?;
        let texture = RgfxTextureCreate {
            obj_id: SOURCE,
            resource_id: 2 + 7 * RGFX_RESOURCE_ID_CHUNK,
            desc: RgfxTextureDescriptor {
                pixel_format: 80,
                texture_type: 2,
                width: SIDE as u32,
                height: SIDE as u32,
                depth: 1,
                mipmap_level_count: 1,
                array_length: 1,
                sample_count: 1,
                usage: 1,
                options: 0x20,
                ..Default::default()
            },
            ..Default::default()
        };
        self.control_post(RGFX_CMD_TEXTURE_CREATE, &texture.as_bytes()[16..])?;
        // 着色器库超过控制环容量，由独立区间传递，最后八字节留给复制确认。
        const _: () = assert!(PRESENT.len() <= 65536 - 8);
        let vertices: [f32; 16] = [
            -1., 1., 0., 1., -1., -1., 0., 1., 1., 1., 0., 1., 1., -1., 0., 1.,
        ];
        let uv: [f32; 8] = [0., 0., 0., 1., 1., 0., 1., 1.];
        unsafe {
            let block = self.base.add(UNIFORM_OFFSET as usize);
            block.cast::<[f32; 16]>().write(vertices);
            block.add(256).cast::<[f32; 8]>().write(uv);
            ptr::copy_nonoverlapping(
                PRESENT.as_ptr(),
                self.base.add(LIB_OFFSET as usize),
                PRESENT.len(),
            );
        }
        let lib = RgfxLibraryFromRegion {
            obj_id: TEX_LIB,
            region_offset: LIB_OFFSET,
            byte_length: PRESENT.len() as u64,
            total_length: PRESENT.len() as u64,
            ack_offset: LIB_OFFSET + 65536 - 8,
            ack_value: TEX_LIB,
            ..Default::default()
        };
        let reply = self.call(RGFX_CMD_LIBRARY_FROM_REGION, &lib.as_bytes()[16..])?;
        let done = RgfxComplete::read_from_bytes(&reply).map_err(|_| "着色器库回复无效")?;
        if done.header.r#type != RGFX_EVT_COMPLETE
            || done.status != RGFX_STATUS_OK
            || self.counter(lib.ack_offset).load(Ordering::Acquire) != TEX_LIB
        {
            return Err(format!("着色器库传递失败 {done:?}").into());
        }
        self.make_pipeline(
            TEX_PIPELINE,
            TEX_LIB,
            "displayPresentVertex",
            "displayPresentFragment",
        )
    }

    pub(super) fn upload(
        &mut self,
        rect: [u16; 4],
        pixels: &[u8],
        shadow: &mut [u8],
    ) -> Result<()> {
        if Some(pixels.len()) != payload_len(rect) || shadow.len() != IMAGE_BYTES {
            return Err("纹理矩形长度错误".into());
        }
        if pixels.is_empty() {
            return Ok(());
        }
        let [x, y, width, _] = rect.map(usize::from);
        // 输入按更新矩形紧密排列，GPU 暂存区保持完整行距。完成后才能复用。
        for (row, src) in pixels.chunks_exact(width * 4).enumerate() {
            let start = ((y + row) * SIDE as usize + x) * 4;
            shadow[start..start + src.len()].copy_from_slice(src);
            unsafe {
                ptr::copy_nonoverlapping(
                    src.as_ptr(),
                    self.base
                        .add(STAGING_OFFSET as usize + row * SIDE as usize * 4),
                    src.len(),
                )
            }
        }
        Ok(())
    }

    pub(super) fn set_colors(&mut self, colors: [[u8; 4]; 4]) {
        // 该区间已专门分给当前上下文。上一条命令完成后才更新下一帧的常量。
        unsafe {
            let block = self.base.add(UNIFORM_OFFSET as usize);
            block.cast::<f32>().write(0.5);
            for (i, c) in colors.iter().enumerate() {
                block
                    .add(256 * (i + 1))
                    .cast::<[f32; 4]>()
                    .write(c.map(|v| f32::from(v) / 255.0));
            }
        }
    }
}
