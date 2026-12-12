use super::*;
use ops::render::*;

fn take<T: FromBytes + zerocopy::KnownLayout + zerocopy::Immutable>(s: &mut &[u8]) -> T {
    let (item, rest) = T::read_from_prefix(s).unwrap();
    *s = rest;
    item
}

fn op<'a>(s: &mut &'a [u8], tag: u16) -> &'a [u8] {
    let h = take::<ops::RgfxOpHeader>(s);
    assert_eq!(h.tag, tag);
    assert_eq!(h.flags, 0);
    let (body, tail) = s.split_at(h.len as usize - size_of::<ops::RgfxOpHeader>());
    *s = tail;
    body
}

#[test]
fn texture_wire_matches_reims() {
    for rect in [FULL, [127, 127, 1, 1], [39, 51, 37, 23], [0; 4]] {
        let (encoded, n) = draw::texture(257, rect);
        let mut bytes = &encoded[..n];
        let header = take::<ops::RgfxCommandBuffer>(&mut bytes);
        assert_eq!(header.header.r#type, RGFX_CMD_COMMAND_BUFFER);
        assert_eq!(header.header.seqno, 257);
        assert_eq!(header.header.size as usize, n);
        assert_eq!((header.queue_obj_id, header.cb_obj_id), (QUEUE, 457));
        assert_eq!(header.op_bytes as usize, bytes.len());
        if rect != [0; 4] {
            assert!(op(&mut bytes, ops::RGFX_OP_ENCODER_BEGIN_BLIT).is_empty());
            let copy = RgfxBlitOpCopyBufferToTexture::read_from_bytes(op(
                &mut bytes,
                RGFX_OP_BLIT_COPY_BUFFER_TO_TEXTURE,
            ))
            .unwrap();
            assert_eq!(
                (copy.source_buffer_obj_id, copy.destination_texture_obj_id),
                (STAGING, SOURCE)
            );
            assert_eq!(
                (copy.source_bytes_per_row, copy.source_bytes_per_image),
                (512, 65536)
            );
            assert_eq!(
                [
                    copy.destination_origin_x,
                    copy.destination_origin_y,
                    copy.source_size_width,
                    copy.source_size_height
                ],
                rect.map(u64::from)
            );
            assert!(op(&mut bytes, ops::RGFX_OP_ENCODER_END).is_empty());
        }
        let mut pass = op(&mut bytes, ops::RGFX_OP_ENCODER_BEGIN_RENDER);
        assert_eq!(take::<ops::RgfxRenderPassDesc>(&mut pass).color_count, 1);
        assert_eq!(
            take::<ops::RgfxRenderPassColorAttachment>(&mut pass).texture_obj_id,
            TARGET
        );
        assert!(pass.is_empty());
        let pipeline = RgfxOpSetRenderPipelineState::read_from_bytes(op(
            &mut bytes,
            RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
        ))
        .unwrap();
        assert_eq!(pipeline.pipeline_obj_id, TEX_PIPELINE);
        for i in 0..2 {
            let attr = RgfxOpSetVertexBuffer::read_from_bytes(op(
                &mut bytes,
                RGFX_OP_RENDER_SET_VERTEX_BUFFER,
            ))
            .unwrap();
            assert_eq!(
                (attr.buffer_obj_id, attr.index, attr.offset),
                (UNIFORMS, i, i * 256)
            );
        }
        let source = RgfxOpSetFragmentTexture::read_from_bytes(op(
            &mut bytes,
            RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE,
        ))
        .unwrap();
        assert_eq!((source.texture_obj_id, source.index), (SOURCE, 0));
        let draw =
            RgfxOpDrawPrimitives::read_from_bytes(op(&mut bytes, RGFX_OP_RENDER_DRAW_PRIMITIVES))
                .unwrap();
        assert_eq!(
            (draw.primitive_type, draw.vertex_start, draw.vertex_count),
            (4, 0, 4)
        );
        assert!(op(&mut bytes, ops::RGFX_OP_ENCODER_END).is_empty());
        assert!(op(&mut bytes, ops::RGFX_OP_ENCODER_BEGIN_BLIT).is_empty());
        let copy = RgfxBlitOpCopyTextureToBuffer::read_from_bytes(op(
            &mut bytes,
            RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER,
        ))
        .unwrap();
        assert_eq!(
            (copy.source_texture_obj_id, copy.destination_buffer_obj_id),
            (TARGET, OUTPUT)
        );
        assert!(op(&mut bytes, ops::RGFX_OP_ENCODER_END).is_empty());
        assert!(op(&mut bytes, ops::RGFX_OP_SUBMITTED).is_empty());
        assert!(bytes.is_empty());
    }
}

#[test]
fn wire_matches_reims() {
    for value in 0..=255u8 {
        let encoded = draw::encode(4, value);
        let mut buf = encoded.as_slice();
        let cmd = take::<ops::RgfxCommandBuffer>(&mut buf);
        assert_eq!(cmd.header.r#type, RGFX_CMD_COMMAND_BUFFER);
        assert_eq!(cmd.header.seqno, 4);
        assert_eq!(cmd.header.size as usize, encoded.len());
        assert_eq!(cmd.queue_obj_id, QUEUE);
        assert_eq!(cmd.cb_obj_id, 204);
        assert_eq!(cmd.op_bytes as usize, buf.len());
        let mut pass = op(&mut buf, ops::RGFX_OP_ENCODER_BEGIN_RENDER);
        assert_eq!(take::<ops::RgfxRenderPassDesc>(&mut pass).color_count, 1);
        let color = take::<ops::RgfxRenderPassColorAttachment>(&mut pass);
        assert_eq!(
            (color.texture_obj_id, color.load_action, color.store_action),
            (TARGET, 2, 1)
        );
        assert!(pass.is_empty());
        let pipeline = RgfxOpSetRenderPipelineState::read_from_bytes(op(
            &mut buf,
            RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE,
        ))
        .unwrap();
        assert_eq!(pipeline.pipeline_obj_id, PIPELINE);
        let vertex =
            RgfxOpSetVertexBuffer::read_from_bytes(op(&mut buf, RGFX_OP_RENDER_SET_VERTEX_BUFFER))
                .unwrap();
        assert_eq!(
            (vertex.buffer_obj_id, vertex.offset, vertex.index),
            (UNIFORMS, 0, 0)
        );
        let mut covered = [false; 16384];
        for i in 1..=4u64 {
            let fragment = RgfxOpSetFragmentBuffer::read_from_bytes(op(
                &mut buf,
                RGFX_OP_RENDER_SET_FRAGMENT_BUFFER,
            ))
            .unwrap();
            assert_eq!(
                (fragment.buffer_obj_id, fragment.offset, fragment.index),
                (UNIFORMS, i * 256, 0)
            );
            let scissor = RgfxOpSetScissorRect::read_from_bytes(op(
                &mut buf,
                RGFX_OP_RENDER_SET_SCISSOR_RECT,
            ))
            .unwrap();
            assert!(
                scissor.width > 0
                    && scissor.height > 0
                    && scissor.x + scissor.width <= SIDE
                    && scissor.y + scissor.height <= SIDE
            );
            for y in scissor.y..scissor.y + scissor.height {
                for x in scissor.x..scissor.x + scissor.width {
                    assert!(!std::mem::replace(
                        &mut covered[(y * SIDE + x) as usize],
                        true
                    ));
                }
            }
            let draw =
                RgfxOpDrawPrimitives::read_from_bytes(op(&mut buf, RGFX_OP_RENDER_DRAW_PRIMITIVES))
                    .unwrap();
            assert_eq!(
                (draw.primitive_type, draw.vertex_start, draw.vertex_count),
                (3, 0, 3)
            );
        }
        assert!(covered.iter().all(|b| *b));
        assert!(op(&mut buf, ops::RGFX_OP_ENCODER_END).is_empty());
        assert!(op(&mut buf, ops::RGFX_OP_ENCODER_BEGIN_BLIT).is_empty());
        let copy = RgfxBlitOpCopyTextureToBuffer::read_from_bytes(op(
            &mut buf,
            RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER,
        ))
        .unwrap();
        assert_eq!(
            (copy.source_texture_obj_id, copy.destination_buffer_obj_id),
            (TARGET, OUTPUT)
        );
        assert_eq!(
            (
                copy.source_size_width,
                copy.source_size_height,
                copy.source_size_depth
            ),
            (128, 128, 1)
        );
        assert_eq!(
            (
                copy.destination_bytes_per_row,
                copy.destination_bytes_per_image
            ),
            (512, 65536)
        );
        assert!(op(&mut buf, ops::RGFX_OP_ENCODER_END).is_empty());
        assert!(op(&mut buf, ops::RGFX_OP_SUBMITTED).is_empty());
        assert!(buf.is_empty());
    }
}
