#include "Window.h"
#include "reims_graphics_wire.h"
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace {
constexpr uint32_t size = 65536;
constexpr unsigned rounds = 48;

bool transfer(int fd, void *data, size_t left) {
    auto *p = static_cast<uint8_t *>(data);
    while (left) {
        auto n = fd == STDIN_FILENO ? read(fd, p, left) : write(fd, p, left);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        left -= n;
        p += n;
    }
    return true;
}

bool send(const void *p, size_t n) { return transfer(STDOUT_FILENO, const_cast<void *>(p), n); }

bool receive(void *p, size_t n) { return transfer(STDIN_FILENO, p, n); }

bool request(uint32_t op, const void *args, uint32_t n) {
    uint32_t head[2] = {op, n};
    return send(head, sizeof(head)) && (!n || send(args, n));
}

bool confirmed(uint8_t op) {
    uint8_t ack = 0;
    return receive(&ack, 1) && ack == op;
}

template <class T> struct Blit {
    RgfxCommandBuffer cmd;
    RgfxOpHeader begin, op;
    T body;
    RgfxOpHeader end, submitted;
};

struct Events {
    RgfxCbSubmitted submitted;
    RgfxCbComplete complete;
};
static_assert(sizeof(Blit<RgfxBlitOpFillBuffer>) == 104);
static_assert(sizeof(Blit<RgfxBlitOpCopyBufferToBuffer>) == 112);
static_assert(sizeof(Events) == 72);

template <class Body>
bool submit(uint8_t *window, uint64_t seq, uint16_t tag, const Body &body, uint64_t &gpuNs) {
    Blit<Body> message{};
    message.cmd.header = {RGFX_CMD_COMMAND_BUFFER, sizeof(message), seq};
    message.cmd.queue_obj_id = (2ULL << RGFX_CONTEXT_OBJ_ID_SHIFT) + 1;
    message.cmd.cb_obj_id = 200 + seq;
    message.cmd.op_bytes = sizeof(message) - sizeof(message.cmd);
    message.begin = {RGFX_OP_ENCODER_BEGIN_BLIT, 0, 8};
    message.op = {tag, 0, 8 + sizeof(Body)};
    message.body = body;
    message.end = {RGFX_OP_ENCODER_END, 0, 8};
    message.submitted = {RGFX_OP_SUBMITTED, 0, 8};
    auto *cmd = window + JK_SUBMIT + RGFX_RING_HEADER_SIZE;
    auto *reply = window + JK_COMPLETE + RGFX_RING_HEADER_SIZE;
    std::memcpy(cmd, &message, sizeof(message));
    if (!request(5, cmd, sizeof(message)) || !receive(reply, sizeof(Events)))
        return false;
    Events events{};
    std::memcpy(&events, reply, sizeof(events));
    const auto &a = events.submitted;
    const auto &b = events.complete;
    if (a.header.type != RGFX_EVT_CB_SUBMITTED || b.header.type != RGFX_EVT_CB_COMPLETE ||
        a.header.size != sizeof(a) || b.header.size != sizeof(b) || a.header.seqno != seq ||
        b.header.seqno != seq || a.cb_obj_id != message.cmd.cb_obj_id || b.cb_obj_id != a.cb_obj_id ||
        b.status != RGFX_CB_OK || b.error_code != 0 || b.gpu_end_ns < b.gpu_start_ns)
        return false;
    gpuNs += b.gpu_end_ns - b.gpu_start_ns;
    return true;
}
}

bool exerciseGPU(uint8_t *window, const char *mode) {
    uint8_t seed = 0;
    if (!send("RGFX05\n", 7) || !receive(&seed, 1) || seed == 0)
        return false;
    uint64_t src = 0, dst = 0, gpuNs = 0;
    if (!request(1, &size, 4) || !receive(&src, 8) || !request(1, &size, 4) || !receive(&dst, 8) ||
        src == 0 || dst == 0 || src == dst)
        return false;
    auto *input = window + JK_UPLOAD;
    auto *output = window + JK_DOWNLOAD;
    std::array<uint8_t, size> expected{};
    for (unsigned i = 0; i < size; ++i)
        input[i] = static_cast<uint8_t>(seed + i * 37 + i / 256);
    uint8_t upload[12] = {};
    std::memcpy(upload, &src, 8);
    uint32_t header[] = {3, size + 12};
    if (!send(header, sizeof(header)) || !send(upload, sizeof(upload)) || !send(input, size) ||
        !confirmed(3))
        return false;
    uint32_t readback[4] = {0, 0, 0, size};
    std::memcpy(readback, &dst, 8);
    for (unsigned i = 0; i < rounds; ++i) {
        RgfxBlitOpFillBuffer fill{};
        fill.buffer_obj_id = dst;
        fill.range_length = size;
        fill.value = static_cast<uint8_t>(seed + i);
        RgfxBlitOpCopyBufferToBuffer copy{src, dst, (i * 157 % 4096) * 4, (i * 41 % 4096) * 4,
                                          1024 + 4 * i};
        if (!submit(window, 2 * i + 1, RGFX_OP_BLIT_FILL_BUFFER, fill, gpuNs) ||
            !submit(window, 2 * i + 2, RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER, copy, gpuNs))
            return false;
        expected.fill(fill.value);
        std::memcpy(expected.data() + copy.destination_offset, input + copy.source_offset, copy.size);
        if (!request(4, readback, sizeof(readback)) || !receive(output, size) ||
            std::memcmp(output, expected.data(), size) != 0)
            return false;
    }
    char done[9];
    if (!request(2, &src, 8) || !confirmed(2) || !request(2, &dst, 8) || !confirmed(2) ||
        !request(6, nullptr, 0) || !receive(done, sizeof(done)) || std::memcmp(done, "RGFXPASS\n", 9))
        return false;
    std::fprintf(stderr, "WINDOW mode=%s commands=%u checked=%u gpu_ns=%llu\nRGFXPASS\n", mode,
                 rounds * 2, size * rounds, gpuNs);
    return true;
}
