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
        let start = size_of::<RgfxRenderPipelineCreate>() as u32;
        let mut pipeline = RgfxRenderPipelineCreate {
            obj_id: PIPELINE,
            vertex_library_obj_id: LIBRARY,
            fragment_library_obj_id: LIBRARY,
            vertex_name_offset: start,
            vertex_name_len: 5,
            fragment_name_offset: start + 5,
            fragment_name_len: 5,
            raster_sample_count: 1,
            max_vertex_amplification_count: 1,
            flags: RGFX_RENDER_PIPELINE_RASTERIZATION_ENABLED,
            color_attachment_count: 1,
            ..Default::default()
        };
        pipeline.colors[0].pixel_format = 80;
        pipeline.colors[0].write_mask = 0xf;
        let mut request = pipeline.as_bytes()[16..].to_vec();
        request.extend_from_slice(b"coverpaint");
        request.resize(request.len().next_multiple_of(8), 0);
        let reply = self.call(RGFX_CMD_RENDER_PIPELINE_CREATE, &request)?;
        let info =
            RgfxPipelineReflection::read_from_bytes(&reply).map_err(|_| "图形管线回复无效")?;
        if info.header.r#type != RGFX_EVT_PIPELINE_REFLECTION
            || info.obj_id != PIPELINE
            || info.status != RGFX_PIPELINE_OK
        {
            return Err(format!("图形管线创建失败 {info:?}").into());
        }
        eprintln!("Reims 图形管线已就绪 cover + paint");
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
