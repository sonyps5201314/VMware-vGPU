use super::render::draw;
use super::*;
use std::io::{Read, Write};
mod buffers;
#[path = "../../guest-wire/metal.rs"]
mod metal_wire;
pub use buffers::display::OutputLink;
pub use metal_wire::SURFACE_BYTES;
mod queues;
#[path = "../../guest-wire/region.rs"]
mod region;

const QUEUE: u64 = (2u64 << RGFX_CONTEXT_OBJ_ID_SHIFT) + 1;
const SIZE: usize = 65536;
const LEN: usize = 104;

fn validate(frame: &[u8; LEN], seq: u64, expected: u8) -> Result<u64> {
    validate_fill(frame, seq, expected, QUEUE, 200 + seq)
}

fn validate_fill(frame: &[u8; LEN], seq: u64, expected: u8, queue: u64, cb: u64) -> Result<u64> {
    let (cmd, mut rest) =
        ops::RgfxCommandBuffer::read_from_prefix(frame).map_err(|_| "命令头不完整")?;
    if cmd.header.r#type != RGFX_CMD_COMMAND_BUFFER
        || cmd.header.size as usize != LEN
        || cmd.header.seqno != seq
        || cmd.queue_obj_id != queue
        || cmd.cb_obj_id != cb
        || cmd.op_bytes != 64
    {
        return Err("客体提交的命令缓冲头不匹配".into());
    }
    for (tag, bytes) in [
        (ops::RGFX_OP_ENCODER_BEGIN_BLIT, 8),
        (RGFX_OP_BLIT_FILL_BUFFER, 40),
        (ops::RGFX_OP_ENCODER_END, 8),
        (ops::RGFX_OP_SUBMITTED, 8),
    ] {
        let (op, body) = ops::RgfxOpHeader::read_from_prefix(rest).map_err(|_| "操作头不完整")?;
        if op.tag != tag || op.len != bytes || op.flags != 0 {
            return Err("操作类型或长度不符".into());
        }
        rest = body;
        if tag == RGFX_OP_BLIT_FILL_BUFFER {
            let (fill, end) =
                RgfxBlitOpFillBuffer::read_from_prefix(rest).map_err(|_| "缺少 GPU 填充参数")?;
            if fill.buffer_obj_id != queue + 1
                || fill.range_location != 0
                || fill.range_length != SIZE as u64
                || fill.value != expected
                || fill.reserved_19 != [0; 7]
            {
                return Err("客体填充对象、范围或数值错误".into());
            }
            rest = end;
        }
    }
    if !rest.is_empty() {
        return Err("操作尾部多余".into());
    }
    Ok(cmd.cb_obj_id)
}

impl Native {
    pub fn serve_live(
        &mut self,
        input: &mut impl Read,
        output: &mut impl Write,
        seed: u8,
    ) -> Result<()> {
        if seed == 0 || self.queue_tested {
            return Err("设备或种子无效".into());
        }
        self.queue_tested = true;
        let mut header = [0; 7];
        input.read_exact(&mut header)?;
        if &header != b"RGFX07\n" {
            return Err("持续绘图握手错误".into());
        }
        self.serve_buffers(input, output, seed, true, true)
    }

    pub fn serve_probe(
        &mut self,
        input: &mut impl Read,
        output: &mut impl Write,
        seed: u8,
    ) -> Result<()> {
        if seed == 0 || self.queue_tested {
            return Err("设备或测试种子无效".into());
        }
        self.queue_tested = true;
        let mut hello = [0; 7];
        input.read_exact(&mut hello)?;
        if &hello == b"RGFX04\n" {
            return self.serve_queues(input, output, seed);
        }
        if &hello == b"RGFX05\n" || &hello == b"RGFX07\n" {
            return self.serve_buffers(input, output, seed, &hello == b"RGFX07\n", false);
        }
        let mut ring = self.setup_queue(0)?;
        let return_pixels = &hello == b"RGFX06\n";
        let textures = return_pixels || &hello == b"RGFX03\n";
        let graphics = textures || &hello == b"RGFX02\n";
        if !graphics && &hello != b"RGFX01\n" {
            return Err(format!("未识别的客体消息 {hello:?}").into());
        }
        eprintln!(
            "{} 连接成功，种子 {seed}",
            if return_pixels {
                "RGFX06"
            } else if textures {
                "RGFX03"
            } else if graphics {
                "RGFX02"
            } else {
                "RGFX01"
            }
        );
        output.write_all(&[seed])?;
        output.flush()?;
        let count = if textures {
            let mut n = [0; 4];
            input.read_exact(&mut n)?;
            let n = u32::from_le_bytes(n);
            if !(1..=draw::STREAM_LIMIT).contains(&n) {
                return Err("帧数超出范围".into());
            }
            u64::from(n)
        } else {
            0
        };
        let mut shadow = vec![0; draw::IMAGE_BYTES];
        let mut displayed = Vec::new();
        for seq in 1..=4 + count {
            let value = seed.wrapping_add((seq as u8).wrapping_mul(29));
            let drawing = graphics && seq > 1;
            let (frame, id) = if seq > 4 {
                let mut head = [0u8; 8];
                input.read_exact(&mut head)?;
                let rect =
                    std::array::from_fn(|i| u16::from_le_bytes([head[i * 2], head[i * 2 + 1]]));
                if seq == 5 && rect != draw::FULL {
                    return Err("首帧必须初始化完整纹理".into());
                }
                let n = draw::payload_len(rect).ok_or("纹理范围无效")?;
                let mut pixels = vec![0; n];
                input.read_exact(&mut pixels)?;
                let (expected, len) = draw::texture(seq, rect);
                let mut cmd = vec![0; len];
                input.read_exact(&mut cmd)?;
                if cmd != expected[..len] {
                    return Err("纹理批次与区域不符".into());
                }
                if seq == 5 {
                    self.setup_texture()?;
                }
                self.upload(rect, &pixels, &mut shadow)?;
                eprintln!("UPLOAD {seq} 矩形 {rect:?} 像素 {n} 命令 {len}");
                (cmd, 200 + seq)
            } else if drawing {
                let mut colors = [[0u8; 4]; 4];
                input.read_exact(colors.as_mut_bytes())?;
                let mut packet = [0; draw::BYTES];
                input.read_exact(&mut packet)?;
                if colors != draw::palette(value) || packet != draw::encode(seq, value) {
                    return Err("图形批次与测试约定不符".into());
                }
                if seq == 2 {
                    self.setup_render()?;
                }
                self.set_colors(colors);
                (packet.to_vec(), 200 + seq)
            } else {
                let mut frame = [0; LEN];
                input.read_exact(&mut frame)?;
                let id = validate(&frame, seq, value)?;
                (frame.to_vec(), id)
            };
            self.post(
                &mut ring,
                RGFX_CMD_COMMAND_BUFFER,
                &frame[size_of::<RgfxMsgHeader>()..],
            )?;
            let mut submitted = false;
            loop {
                let reply = self.receive(&mut ring)?;
                let (header, _) =
                    RgfxMsgHeader::read_from_prefix(&reply).map_err(|_| "无效的回复")?;
                match header.r#type {
                    RGFX_EVT_CB_SUBMITTED => {
                        let ack =
                            RgfxCbSubmitted::read_from_bytes(&reply).map_err(|_| "提交事件错误")?;
                        if submitted || ack.cb_obj_id != id {
                            return Err("提交事件与命令不对应".into());
                        }
                        submitted = true;
                        output.write_all(&reply)?;
                        output.flush()?;
                    }
                    RGFX_EVT_CB_SCHEDULED => continue,
                    RGFX_EVT_CB_COMPLETE => {
                        let done =
                            RgfxCbComplete::read_from_bytes(&reply).map_err(|_| "完成事件错误")?;
                        if !submitted
                            || done.cb_obj_id != id
                            || done.status != RGFX_CB_OK
                            || done.error_code != 0
                        {
                            return Err(format!("GPU 执行异常 {done:?}").into());
                        }
                        let mut data = vec![0; SIZE];
                        // 此队列只允许一条在途命令，数据块位于其提交环后 256 KiB，完成事件已发布。
                        unsafe {
                            ptr::copy_nonoverlapping(
                                self.base.add(ring.sq as usize + 0x40000),
                                data.as_mut_ptr(),
                                SIZE,
                            )
                        }
                        let sample = if seq > 4 {
                            if let Some(i) =
                                data.iter().zip(&shadow).position(|(got, want)| got != want)
                            {
                                return Err(format!(
                                    "第 {seq} 帧纹理偏移 {i} 预期 {} 实际 {}",
                                    shadow[i], data[i]
                                )
                                .into());
                            }
                            let hash = draw::digest(data.iter().copied());
                            if let Some(path) = std::env::var_os("VGPU_CAPTURE_DIR") {
                                let file =
                                    std::path::Path::new(&path).join(format!("frame-{seq}.bgra"));
                                std::fs::File::create_new(file)?.write_all(&data)?;
                            }
                            eprintln!("TEXTURE {seq} 128x128 BGRA8 摘要 {hash:016x}");
                            hash.to_le_bytes()
                        } else if drawing {
                            let (sx, sy) = draw::split(value);
                            let palette = draw::palette(value);
                            for (i, &px) in data.as_chunks::<4>().0.iter().enumerate() {
                                let (x, y) = (i as u64 % draw::SIDE, i as u64 / draw::SIDE);
                                let [r, g, b, a] =
                                    palette[usize::from(x >= sx) + 2 * usize::from(y >= sy)];
                                if px != [b, g, r, a] {
                                    return Err(format!(
                                        "GPU 像素 ({x},{y}) 预期 {:?} 实际 {px:?}",
                                        [b, g, r, a]
                                    )
                                    .into());
                                }
                            }
                            let hash = draw::digest(data.iter().copied());
                            if hash != draw::expected(value) {
                                return Err("整帧摘要不一致".into());
                            }
                            if let Some(path) = std::env::var_os("VGPU_CAPTURE_DIR") {
                                let file =
                                    std::path::Path::new(&path).join(format!("frame-{seq}.bgra"));
                                std::fs::File::create_new(file)?.write_all(&data)?;
                            }
                            eprintln!(
                                "DRAW {seq} 128x128 BGRA8 4 次绘制 分界 {sx},{sy} 摘要 {hash:016x}"
                            );
                            hash.to_le_bytes()
                        } else {
                            if data.iter().any(|&b| b != value) {
                                return Err("GPU 缓冲区数据不匹配".into());
                            }
                            data[SIZE - 8..].try_into()?
                        };
                        output.write_all(&reply)?;
                        output.write_all(&sample)?;
                        if return_pixels && drawing {
                            // 差分依据是两次 GPU 回读。几何绘制也可以改变整张图。
                            let rect = region::dirty(&displayed, &data);
                            let bytes = draw::payload_len(rect).ok_or("回传矩形越界")?;
                            let mut delta = Vec::with_capacity(8 + bytes);
                            region::append(&data, rect, &mut delta);
                            output.write_all(&delta)?;
                            eprintln!("RETURN {seq} 矩形 {rect:?} 像素 {bytes}");
                            displayed = data;
                        }
                        output.flush()?;
                        let mut confirm = [0; 3];
                        input.read_exact(&mut confirm)?;
                        if confirm != [0xac, seq as u8, value] {
                            return Err(format!("客体确认不匹配 {confirm:?}").into());
                        }
                        if return_pixels && drawing {
                            let mut seen = [0; 8];
                            input.read_exact(&mut seen)?;
                            if seen != sample {
                                return Err("客体重建画面与 GPU 回读不一致".into());
                            }
                            eprintln!("PRESENT {seq} {:016x}", u64::from_le_bytes(seen));
                        }
                        eprintln!(
                            "序列 {seq} 对象 {id} 值 {value} GPU {}..{} 已校验 {SIZE} 字节，客体确认",
                            done.gpu_start_ns, done.gpu_end_ns
                        );
                        break;
                    }
                    kind => return Err(format!("意外事件 {kind}").into()),
                }
            }
        }
        let mut finish = [0; 9];
        input.read_exact(&mut finish)?;
        if &finish != b"RGFXPASS\n" {
            return Err(format!("客体验证失败 {finish:?}").into());
        }
        eprintln!("RGFXPASS");
        Ok(())
    }
}

#[cfg(test)]
#[path = "../../guest-wire/packet.rs"]
mod packet;

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn decode_guest_wire() {
        let msg = packet::fill(3, 127);
        assert_eq!(validate(&msg, 3, 127).unwrap(), 203);
        assert!(validate(&msg, 2, 127).is_err());
        assert!(validate(&msg, 3, 128).is_err());
        for index in 0..LEN {
            let mut bad = msg;
            bad[index] ^= 1;
            assert!(validate(&bad, 3, 127).is_err(), "偏移 {index}");
        }
        assert!(!packet::verify(3, [127; 8], &[0; 80]));
    }
}
