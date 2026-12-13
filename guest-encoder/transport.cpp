#include "RgfxEncoder.hpp"

// 此构建仅链接转发路径。每个 encoder 只提交一次，输出存储由调用方独占。
RgfxRingWriter::RgfxRingWriter(RgfxForward forward, void *context, uint32_t capacity)
    : m_header(nullptr), m_data(nullptr), m_dataSize(capacity), m_mask(0), m_ringId(0),
      m_doorbell(nullptr), m_doorbellContext(nullptr), m_forward(forward),
      m_forwardContext(context), m_produced(0), m_nextSeqno(1) {}

RgfxRingWriter::~RgfxRingWriter() = default;

bool RgfxRingWriter::fits(uint32_t size) const
{
    return size >= sizeof(RgfxMsgHeader) && (size & 7) == 0 && size <= m_dataSize;
}

bool RgfxRingWriter::post(uint32_t type, const void *message, uint32_t size, uint64_t *seq,
                          const std::function<void()> &, const std::function<void(uint64_t)> &before,
                          bool, uint32_t stamp, RgfxPublishVia *via)
{
    if (type != RGFX_CMD_COMMAND_BUFFER || !fits(size) || stamp || via || !m_forward)
        return false;
    uint64_t assigned = 0;
    if (!m_forward(m_forwardContext, message, size, &assigned, nullptr))
        return false;
    if (before) before(assigned);
    if (seq) *seq = assigned;
    return true;
}

namespace {
constexpr uint64_t context = uint64_t{2} << RGFX_CONTEXT_OBJ_ID_SHIFT;
constexpr uint64_t queue = context + 1, output = context + 2, uniforms = context + 5;
constexpr uint64_t target = context + 6, shader = context + 8, present = context + 9;
constexpr uint64_t staging = context + 10, source = context + 11;

struct Packet {
    uint8_t *destination;
    uint64_t sequence;
    uint32_t size;
};

bool forward(void *contextPtr, const void *message, uint32_t size, uint64_t *seq, uint32_t *)
{
    auto &p = *static_cast<Packet *>(contextPtr);
    std::memcpy(p.destination, message, size);
    RgfxMsgHeader h{RGFX_CMD_COMMAND_BUFFER, size, p.sequence};
    std::memcpy(p.destination, &h, sizeof h);
    *seq = p.sequence;
    p.size = size;
    return true;
}

void begin(RgfxEncoder &encoder, uint64_t pipeline)
{
    RgfxRenderPassColorAttachment color{};
    color.texture_obj_id = target;
    color.load_action = 2;
    color.store_action = 1;
    encoder.beginRenderPass({}, &color, 1);
    encoder.renderSetRenderPipelineState(pipeline);
    encoder.renderSetVertexBuffer(uniforms, 0, 0);
}

void readback(RgfxEncoder &encoder)
{
    encoder.endEncoder();
    encoder.beginBlitPass();
    encoder.blitCopyTextureToBuffer(target, output, 0, 0, 0, 0, 0, 128, 128, 1, 0, 512, 65536);
    encoder.endEncoder();
}

void draw(RgfxEncoder &encoder, uint16_t x, uint16_t y)
{
    begin(encoder, shader);
    for (unsigned i = 0; i < 4; ++i) {
        encoder.renderSetFragmentBuffer(uniforms, 256 * (i + 1), 0);
        encoder.renderSetScissorRect((i & 1) ? x : 0, (i & 2) ? y : 0,
                                     (i & 1) ? 128 - x : x, (i & 2) ? 128 - y : y);
        encoder.renderDrawPrimitives(3, 0, 3);
    }
    readback(encoder);
}

void texture(RgfxEncoder &encoder, uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    if (w) {
        encoder.beginBlitPass();
        encoder.blitCopyBufferToTexture(staging, source, 0, 512, 65536, w, h, 1, 0, 0, x, y, 0);
        encoder.endEncoder();
    }
    begin(encoder, present);
    encoder.renderSetVertexBuffer(uniforms, 256, 1);
    encoder.renderSetFragmentTexture(source, 0);
    encoder.renderDrawPrimitives(4, 0, 4);
    readback(encoder);
}
}

extern "C" uint32_t vgpu_queue_fill(uint64_t round, uint32_t lane, uint8_t value,
                                    uint8_t *out, uint32_t capacity) noexcept
{
    if (!out || !round || round > 4096 || lane > 1 || capacity < 896)
        return 0;
    try {
        Packet p{out, round, 0};
        RgfxRingWriter writer(forward, &p, capacity);
        RgfxEncoder encoder(writer, queue + lane * 2, 200 + round * 2 + lane, 896);
        encoder.beginBlitPass();
        encoder.blitFillBuffer(output + lane * 2, 0, 65536, value);
        encoder.endEncoder();
        encoder.appendSubmitted();
        uint64_t assigned = 0;
        return encoder.finish(&assigned) && assigned == round ? p.size : 0;
    } catch (...) {
        return 0;
    }
}

extern "C" uint32_t vgpu_buffer_blit(uint64_t seq, uint64_t src, uint64_t dst,
                                    uint32_t srcOffset, uint32_t dstOffset, uint32_t length,
                                    uint8_t byte, uint8_t *out, uint32_t capacity) noexcept
{
    if (!out || !seq || !dst || src == dst || capacity < 896 || !length || length > 65536 ||
        srcOffset > 65536 - length || dstOffset > 65536 - length ||
        ((srcOffset | dstOffset | length) & 3) || (!src && srcOffset))
        return 0;
    try {
        Packet p{out, seq, 0};
        RgfxRingWriter writer(forward, &p, capacity);
        RgfxEncoder encoder(writer, queue, 200 + seq, 896);
        encoder.beginBlitPass();
        if (src)
            encoder.blitCopyBufferToBuffer(src, dst, srcOffset, dstOffset, length);
        else
            encoder.blitFillBuffer(dst, dstOffset, length, byte);
        encoder.endEncoder();
        encoder.appendSubmitted();
        uint64_t posted = 0;
        return encoder.finish(&posted) && posted == seq ? p.size : 0;
    } catch (...) {
        return 0;
    }
}

extern "C" uint32_t vgpu_encode(uint64_t seq, uint8_t value, uint16_t x, uint16_t y,
                                 uint16_t w, uint16_t h, uint8_t *out, uint32_t capacity) noexcept
{
    if (!out || !seq || seq > 1028 || capacity < 896)
        return 0;
    try {
        Packet p{out, seq, 0};
        RgfxRingWriter writer(forward, &p, capacity);
        RgfxEncoder encoder(writer, queue, 200 + seq, 896);
        if (seq == 1) {
            encoder.beginBlitPass();
            encoder.blitFillBuffer(output, 0, 65536, value);
            encoder.endEncoder();
        } else if (seq < 5) {
            if (!x || x >= 128 || !y || y >= 128) return 0;
            draw(encoder, x, y);
        } else {
            if (x+w > 128 || y+h > 128 || ((!w || !h) && (x || y || w || h))) return 0;
            texture(encoder, x, y, w, h);
        }
        encoder.appendSubmitted();
        uint64_t assigned = 0;
        return encoder.finish(&assigned) && assigned == seq ? p.size : 0;
    } catch (...) {
        return 0;
    }
}
