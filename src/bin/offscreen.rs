use metal2vulkan_runtime as rt;
use std::error::Error;
use std::sync::mpsc;
use std::time::Duration;
use zerocopy::IntoBytes;

type Result<T> = std::result::Result<T, Box<dyn Error>>;

const SHADERS: &[u8] =
    include_bytes!("../../reims-vgpu/crates/reims-vgpu-vulkan/metallibs/shaders.metallib");
const WIDTH: u32 = 128;
const HEIGHT: u32 = 96;
const PITCH: u64 = WIDTH as u64 * 4;
const FRAME: rt::Region = rt::Region {
    origin: [0; 3],
    size: [WIDTH, HEIGHT, 1],
};

fn open_device(filter: &str) -> Result<rt::Device> {
    let instance = rt::Instance::new(&[])?;
    let (_, api) = instance.raw();
    for physical in instance.physical_devices()? {
        // 实例在查询期间持有该设备，读取 Vulkan 返回的固定长度名称。
        let props = unsafe { api.get_physical_device_properties(physical.raw()) };
        let name = props.device_name_as_c_str()?.to_string_lossy();
        println!("Vulkan 设备 {name}");
        if !name.to_lowercase().contains(&filter.to_lowercase()) {
            continue;
        }
        physical
            .check()
            .map_err(|e| format!("设备能力不足 {e:?}"))?;
        return Ok(rt::Device::new(&physical, rt::DeviceOptions::default())?);
    }
    Err(format!("找不到设备 {filter}").into())
}

fn pipeline(device: &rt::Device) -> Result<rt::RenderPipelineState> {
    let lib = rt::Library::from_metallib(SHADERS)?;
    let stage = |name: &str| -> Result<_> {
        let func = lib
            .function(name)
            .map_err(|e| format!("加载着色器 {name} 失败 {e:?}"))?;
        Ok(rt::StageSource::Function(rt::FunctionDescriptor::new(func)))
    };
    let mut desc = rt::RenderPipelineDescriptor::new(stage("displayPresentVertex")?);
    desc.fragment = Some(stage("displayPresentFragment")?);
    desc.color_attachments[0] = Some(rt::ColorAttachmentDescriptor::new(
        rt::PixelFormat::RGBA8Unorm,
    ));
    Ok(device.new_render_pipeline_state(&desc, |samplers| {
        if !matches!(samplers, [rt::NumberedSampler::Constexpr(_)]) {
            return Err(rt::Error::Unsupported(rt::Gap::KernelInput {
                kind: rt::KernelInputKind::ConstexprSampler,
            }));
        }
        Ok(vec![rt::IndexClass::Sampler.range().start])
    })?)
}

fn main() -> Result<()> {
    let gpu = std::env::args()
        .nth(1)
        .unwrap_or_else(|| "NVIDIA".to_string());
    let device = open_device(&gpu)?;
    let _samplers = device.grant_indices(
        rt::IndexClass::Sampler,
        rt::IndexClass::Sampler.range().start,
        1,
    )?;
    let state = pipeline(&device)?;
    let queue = device.new_command_queue(4)?;
    let mut td = rt::TextureDescriptor::new(
        rt::TextureType::Type2D,
        rt::PixelFormat::RGBA8Unorm,
        WIDTH,
        HEIGHT,
    );
    td.storage_mode = rt::StorageMode::Shared;
    td.usage = rt::TextureUsage::SHADER_READ;
    let first = rt::IndexClass::Texture.range().start;
    let _textures = device.grant_indices(rt::IndexClass::Texture, first, 2)?;
    let src = device.new_texture(&td, Some(first))?;
    td.usage = rt::TextureUsage::RENDER_TARGET;
    let dst = device.new_texture(&td, Some(first + 1))?;
    let mut pass = rt::RenderPassDescriptor::default();
    let color = &mut pass.color_attachments[0];
    color.texture = Some(dst.clone());
    color.load_action = rt::LoadAction::Clear;
    color.store_action = rt::StoreAction::Store;
    let vertices: [f32; 16] = [
        -1., 1., 0., 1., -1., -1., 0., 1., 1., 1., 0., 1., 1., -1., 0., 1.,
    ];
    let uv: [f32; 8] = [0., 0., 0., 1., 1., 0., 1., 1.];
    let mut input = Vec::new();
    for y in 0..HEIGHT {
        for x in 0..WIDTH {
            input.extend([x as u8 * 2, y as u8 * 2, (x ^ y) as u8, 255]);
        }
    }
    src.replace_region(
        FRAME,
        0,
        0,
        input.as_slice().into(),
        PITCH,
        PITCH * HEIGHT as u64,
    )?;
    for seq in 1..=2 {
        if seq == 2 {
            let patch = [245u8, 33, 133, 255].repeat(7 * 5);
            let area = rt::Region {
                origin: [17, 29, 0],
                size: [7, 5, 1],
            };
            src.replace_region(area, 0, 0, patch.as_slice().into(), 28, 140)?;
            for y in 29..34 {
                let idx = y * PITCH as usize + 17 * 4;
                input[idx..idx + 28].copy_from_slice(&patch[..28]);
            }
        }
        let cb = queue.command_buffer()?;
        let mut encoder = cb.render_command_encoder(&pass)?;
        encoder.set_render_pipeline_state(&state)?;
        encoder.set_vertex_bytes(vertices.as_bytes(), 0)?;
        encoder.set_vertex_bytes(uv.as_bytes(), 1)?;
        encoder.set_fragment_texture(Some(&src), 0)?;
        encoder.draw_primitives(rt::PrimitiveType::TriangleStrip, 0, 4, 1, 0)?;
        encoder.end_encoding();
        let (tx, rx) = mpsc::sync_channel(1);
        cb.add_completed_handler(move |cmd| {
            let _ = tx.send((
                cmd.status(),
                cmd.error(),
                cmd.gpu_start_time(),
                cmd.gpu_end_time(),
            ));
        })?;
        cb.commit()?;
        let (status, error, start, end) = rx.recv_timeout(Duration::from_secs(15))?;
        println!("提交 {seq} 状态 {status:?} 错误 {error:?} GPU 时间戳 {start}..{end}");
        if error.is_some() || status != rt::CommandBufferStatus::Completed {
            return Err("GPU 执行失败".into());
        }
        let mut got = vec![0u8; input.len()];
        dst.get_bytes(&mut got, PITCH, PITCH * HEIGHT as u64, FRAME, 0, 0)?;
        if let Some(i) = got.iter().zip(&input).position(|(a, b)| a != b) {
            return Err(format!("偏移 {i} 读回 {} 预期 {}", got[i], input[i]).into());
        }
        println!("第 {seq} 帧逐字节一致，共 {} 字节", got.len());
    }
    Ok(())
}
