#pragma once

#include "Window.h"
#include "reims_graphics_wire.h"
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>
#include <unistd.h>

namespace jk {
// 逻辑地址仍使用 Reims 区域偏移。映射里只有应用独占的 384 KiB。
class WindowTransport {
    static constexpr uint64_t base = RGFX_CONTEXT_ALLOCATIONS_OFFSET;
    static constexpr uint32_t sqSize = 32768;
    static constexpr uint32_t cqSize = 16384;
    static constexpr uint64_t bufferBytes = 65536;
    static constexpr uint64_t queue = (2ULL << RGFX_CONTEXT_OBJ_ID_SHIFT) + 1;
    static_assert(JK_SUBMIT + RGFX_RING_HEADER_SIZE + sqSize <= JK_COMPLETE);
    static_assert(JK_COMPLETE + RGFX_RING_HEADER_SIZE + cqSize <= JK_UPLOAD);
    static_assert(JK_UPLOAD + bufferBytes <= JK_DOWNLOAD &&
                  JK_DOWNLOAD + bufferBytes <= JK_WINDOW_SIZE);

    uint8_t *window;
    const int input, output;
    RgfxRingHeader *sq, *cq;
    std::mutex wire, state;
    std::condition_variable work, replies;
    bool pending = false, closing = false, drained = false, opened = false;
    uint64_t serial = 2, uploads = 0, readbacks = 0, commands = 0, cpuBells = 0;
    uint64_t signals = 0, created = 0, released = 0, gpuNs = 0, src = 0, dst = 0;
    uint64_t texture = 0;
    uint64_t taken = 0, posted = 0;
    std::thread worker;

    static void ensure(bool ok, const char *what) {
        if (!ok) {
            std::fprintf(stderr, "窗口传输失败 %s\n", what);
            _exit(6);
        }
    }

    void sendBytes(const void *data, size_t length) {
        auto *bytes = static_cast<const uint8_t *>(data);
        while (length) {
            const auto n = write(output, bytes, length);
            if (n < 0 && errno == EINTR)
                continue;
            ensure(n > 0, "宿主写入");
            length -= n;
            bytes += n;
        }
    }

    void receive(void *data, size_t length) {
        auto *bytes = static_cast<uint8_t *>(data);
        while (length) {
            const auto n = read(input, bytes, length);
            if (n < 0 && errno == EINTR)
                continue;
            ensure(n > 0, "宿主回传");
            length -= n;
            bytes += n;
        }
    }

    void request(uint32_t kind, const void *data, uint32_t n) {
        const uint32_t head[] = {kind, n};
        sendBytes(head, sizeof(head));
        if (n)
            sendBytes(data, n);
    }

    void ack(uint8_t expected) {
        uint8_t value = 0;
        receive(&value, 1);
        ensure(value == expected, "对象操作回执");
    }

    // 先写完回读，再发布完成记录。与上游 RgfxReplyReader 的 armAndCheck 配对。
    void publish(const RgfxCbComplete &done) {
        uint8_t *data = window + JK_COMPLETE + RGFX_RING_HEADER_SIZE;
        const uint64_t remaining = cqSize - posted % cqSize;
        const uint64_t pad = remaining < sizeof(done) ? remaining : 0;
        const auto consumed = __atomic_load_n(&cq->consumer, __ATOMIC_ACQUIRE);
        ensure(consumed <= posted && posted - consumed + pad + sizeof(done) <= cqSize, "完成环已满");
        if (pad) {
            const uint32_t header[] = {RGFX_MSG_PAD, static_cast<uint32_t>(pad)};
            std::memcpy(data + posted % cqSize, header, sizeof(header));
            posted += pad;
        }
        std::memcpy(data + posted % cqSize, &done, sizeof(done));
        posted += sizeof(done);
        __atomic_store_n(&cq->completed_seqno, done.header.seqno, __ATOMIC_RELEASE);
        __atomic_store_n(&cq->producer, posted, __ATOMIC_SEQ_CST);
        if (__atomic_exchange_n(&cq->armed, 0u, __ATOMIC_SEQ_CST)) {
            std::lock_guard<std::mutex> guard(state);
            ++signals;
            replies.notify_one();
        }
    }

    static void checkRange(uint64_t pos, uint64_t length) {
        ensure(length && pos < bufferBytes && length <= bufferBytes - pos && ((pos | length) & 3) == 0,
               "读写范围");
    }

    void upload(uint64_t from, uint64_t n) {
        checkRange(from, n);
        const uint32_t header[] = {3, static_cast<uint32_t>(12 + n)};
        const auto offset = static_cast<uint32_t>(from);
        sendBytes(header, sizeof(header));
        sendBytes(&src, sizeof(src));
        sendBytes(&offset, sizeof(offset));
        sendBytes(window + JK_UPLOAD + offset, n);
        ack(3);
        uploads += n;
    }

    void submit(const uint8_t *data, uint32_t length) {
        std::lock_guard<std::mutex> guard(wire);
        RgfxCommandBuffer cmd{};
        ensure(length >= sizeof(cmd), "命令截断");
        std::memcpy(&cmd, data, sizeof(cmd));
        const auto seq = commands + 1;
        ensure(opened && src && dst && cmd.queue_obj_id == queue && cmd.header.seqno == seq &&
                   cmd.header.type == RGFX_CMD_COMMAND_BUFFER && cmd.header.size == length &&
                   cmd.op_bytes == length - sizeof(cmd),
               "命令头");
        // 每个 blit 编码器占一个栅栏槽，复用前多一条等待指令。
        uint16_t first = 0;
        ensure(length >= sizeof(cmd) + sizeof(first), "编码器标记截断");
        std::memcpy(&first, data + sizeof(cmd), sizeof(first));
        const bool render = first == RGFX_OP_ENCODER_BEGIN_RENDER;
        const bool draw = render && length == 968;
        ensure(!render || (texture && (length == 504 || draw)), "渲染通道长度");
        const size_t opAt =
            sizeof(cmd) + (render ? length - 200 : 0) + sizeof(RgfxOpHeader) + (seq > 8 ? 16 : 0);
        RgfxOpHeader op{};
        ensure(length >= opAt + sizeof(op), "操作截断");
        std::memcpy(&op, data + opAt, sizeof(op));
        const bool textureWrite = op.tag == RGFX_OP_BLIT_COPY_BUFFER_TO_TEXTURE;
        const auto trailing =
            textureWrite ? sizeof(RgfxOpHeader) + sizeof(RgfxBlitOpCopyTextureToBuffer) : 0;
        ensure(op.len >= sizeof(op) && opAt + op.len + trailing + 24 == length && !op.flags,
               "操作长度");
        const auto *body = data + opAt + sizeof(op);
        uint64_t offset = 0, n = 0;
        if (op.tag == RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER) {
            RgfxBlitOpCopyBufferToBuffer copy{};
            ensure(op.len == sizeof(op) + sizeof(copy), "拷贝长度");
            std::memcpy(&copy, body, sizeof(copy));
            ensure(copy.source_buffer_obj_id == src && copy.destination_buffer_obj_id == dst,
                   "拷贝对象");
            offset = copy.destination_offset;
            n = copy.size;
            checkRange(offset, n);
            upload(copy.source_offset, n);
        } else if (textureWrite || op.tag == RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER) {
            ensure(texture != 0, "纹理未注册");
            if (textureWrite) {
                RgfxBlitOpCopyBufferToTexture update{};
                ensure(op.len == sizeof(op) + sizeof(update), "纹理写入长度");
                std::memcpy(&update, body, sizeof(update));
                ensure(update.source_buffer_obj_id == src &&
                           update.destination_texture_obj_id == texture,
                       "纹理写入对象");
                upload(update.source_offset, update.source_bytes_per_image);
                body += sizeof(update);
                std::memcpy(&op, body, sizeof(op));
                body += sizeof(op);
            }
            RgfxBlitOpCopyTextureToBuffer read{};
            ensure(op.tag == RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER &&
                       op.len == sizeof(op) + sizeof(read) && !op.flags,
                   "纹理回读长度");
            std::memcpy(&read, body, sizeof(read));
            ensure(read.source_texture_obj_id == texture && read.destination_buffer_obj_id == dst &&
                       read.destination_offset == 0 && read.destination_bytes_per_image == bufferBytes,
                   "纹理回读对象");
            n = bufferBytes;
        } else {
            RgfxBlitOpFillBuffer fill{};
            ensure(op.tag == RGFX_OP_BLIT_FILL_BUFFER && op.len == sizeof(op) + sizeof(fill),
                   "填充类型");
            std::memcpy(&fill, body, sizeof(fill));
            ensure(fill.buffer_obj_id == dst, "填充对象");
            offset = fill.range_location;
            n = fill.range_length;
            checkRange(offset, n);
        }
        if (draw) {
            ensure(op.tag == RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER, "绘制后必须回读");
            upload(0, 1040);
        }
        request(5, data, length);
        RgfxCbComplete done{};
        receive(&done, sizeof(done));
        ensure(done.header.type == RGFX_EVT_CB_COMPLETE && done.header.size == sizeof(done) &&
                   done.header.seqno == seq && done.cb_obj_id == cmd.cb_obj_id &&
                   done.status == RGFX_CB_OK && !done.error_code &&
                   done.gpu_end_ns >= done.gpu_start_ns,
               "宿主完成事件");
        struct {
            uint64_t id;
            uint32_t at, size;
        } query{dst, static_cast<uint32_t>(offset), static_cast<uint32_t>(n)};
        request(4, &query, sizeof(query));
        receive(window + JK_DOWNLOAD + offset, n);
        readbacks += n;
        gpuNs += done.gpu_end_ns - done.gpu_start_ns;
        ++commands;
        publish(done);
    }

    void service() {
        for (;;) {
            {
                std::unique_lock<std::mutex> guard(state);
                work.wait(guard, [&] { return pending || closing; });
                if (!pending && closing)
                    break;
                pending = false;
            }
            const auto produced = __atomic_load_n(&sq->producer, __ATOMIC_ACQUIRE);
            ensure(produced >= taken && produced - taken <= sqSize && produced % 8 == 0, "提交计数");
            while (taken < produced) {
                uint32_t head[2];
                const auto at = taken % sqSize;
                const auto *p = window + JK_SUBMIT + RGFX_RING_HEADER_SIZE + at;
                std::memcpy(head, p, sizeof(head));
                const auto size = head[1];
                ensure(size >= 8 && size % 8 == 0 && size <= produced - taken && size <= sqSize - at,
                       "提交记录越界");
                if (head[0] == RGFX_MSG_PAD)
                    ensure(size == sqSize - at, "提交填充");
                else
                    submit(p, size);
                taken += size;
                __atomic_store_n(&sq->consumer, taken, __ATOMIC_RELEASE);
            }
        }
    }

  public:
    explicit WindowTransport(uint8_t *p, int in = STDIN_FILENO, int out = STDOUT_FILENO)
        : window(p), input(in), output(out) {
        for (size_t i = 0; i < JK_WINDOW_SIZE; ++i)
            ensure(!window[i], "窗口未清零");
        sq = new (window + JK_SUBMIT) RgfxRingHeader{};
        cq = new (window + JK_COMPLETE) RgfxRingHeader{};
        sq->consumer_idle = RGFX_CONSUMER_ASLEEP;
        worker = std::thread(&WindowTransport::service, this);
    }

    ~WindowTransport() {
        if (worker.joinable())
            requestLocal(1, nullptr, nullptr);
    }

    uint8_t start(void *profile, size_t size) {
        uint8_t seed = 0;
        sendBytes("RGFX07\n", 7);
        receive(&seed, 1);
        ensure(seed != 0, "种子");
        request(7, nullptr, 0);
        receive(profile, size);
        return seed;
    }

    bool wait(uint64_t last, uint64_t *now) {
        std::unique_lock<std::mutex> guard(state);
        replies.wait(guard, [&] { return signals != last || drained; });
        *now = signals;
        return signals != last;
    }

    uint64_t requestLocal(uint32_t n, const void *data, RgfxPipelineReflection *reflection) {
        if (!n) {
            std::lock_guard<std::mutex> guard(state);
            pending = true;
            ++cpuBells;
            work.notify_one();
            return 0;
        }
        if (n == 1) {
            {
                std::lock_guard<std::mutex> guard(state);
                closing = true;
                work.notify_one();
            }
            worker.join();
            std::lock_guard<std::mutex> guard(state);
            drained = true;
            replies.notify_one();
            return signals;
        }
        std::lock_guard<std::mutex> guard(wire);
        if (n == UINT32_MAX) {
            ensure(!opened && drained && created == released && taken == sq->producer &&
                       posted == cq->consumer && cq->completed_seqno == commands,
                   "未完成清理");
            request(6, nullptr, 0);
            char pass[9];
            receive(pass, sizeof(pass));
            ensure(std::memcmp(pass, "RGFXPASS\n", 9) == 0, "退出确认");
            std::fprintf(
                stderr,
                "METAL_SERVICE commands=%llu created=%llu released=%llu upload=%llu readback=%llu "
                "bells=%llu interrupts=%llu submit_bytes=%llu complete_bytes=%llu gpu_ns=%llu\n",
                commands, created, released, uploads, readbacks, cpuBells, signals, taken, posted,
                gpuNs);
            return commands;
        }
        RgfxMsgHeader header{};
        ensure(data && n >= sizeof(header), "控制消息");
        std::memcpy(&header, data, sizeof(header));
        ensure(header.size == n, "控制消息大小");
        if (header.type == RGFX_CMD_QUEUE_CREATE) {
            RgfxQueueCreate q{};
            ensure(n == sizeof(q) && !opened, "创建队列");
            std::memcpy(&q, data, sizeof(q));
            ensure(q.obj_id == queue && q.submit_offset == base + JK_SUBMIT &&
                       q.complete_offset == base + JK_COMPLETE && q.submit_data_size == sqSize &&
                       q.complete_data_size == cqSize,
                   "队列布局");
            opened = true;
        } else if (header.type == RGFX_CMD_OBJECT_DESTROY) {
            RgfxObjectDestroy d{};
            ensure(n == sizeof(d), "对象销毁");
            std::memcpy(&d, data, sizeof(d));
            if (d.obj_id == queue) {
                ensure(opened && drained, "队列尚未完成");
                opened = false;
            } else {
                request(2, &d.obj_id, sizeof(d.obj_id));
                ack(2);
                if (d.obj_id == texture)
                    texture = 0;
                ++released;
            }
        } else {
            ensure(opened &&
                       (header.type == RGFX_CMD_BUFFER_OVER_HOST_MEMORY ||
                        header.type == RGFX_CMD_FENCE_CREATE || header.type == RGFX_CMD_TEXTURE_CREATE ||
                        (header.type == RGFX_CMD_LIBRARY_CREATE && n <= 8192) ||
                        (header.type == RGFX_CMD_RENDER_PIPELINE_CREATE && reflection && n == 512)),
                   "非预期对象");
            if (header.type == RGFX_CMD_BUFFER_OVER_HOST_MEMORY) {
                RgfxBufferOverHostMemory b{};
                ensure(n == sizeof(b), "缓冲区创建");
                std::memcpy(&b, data, sizeof(b));
                ensure(b.length == bufferBytes && (b.region_offset == base + JK_UPLOAD ||
                                                   b.region_offset == base + JK_DOWNLOAD),
                       "缓冲区布局");
                auto &id = b.region_offset == base + JK_UPLOAD ? src : dst;
                ensure(!id && b.obj_id, "重复绑定");
                id = b.obj_id;
            } else if (header.type == RGFX_CMD_TEXTURE_CREATE) {
                RgfxTextureCreate t{};
                ensure(n == sizeof(t) && !texture, "纹理创建长度");
                std::memcpy(&t, data, sizeof(t));
                ensure(t.obj_id && t.desc.width == 128 && t.desc.height == 128 &&
                           t.desc.pixel_format == 80,
                       "纹理描述");
                texture = t.obj_id;
            }
            request(1, data, n);
            ack(1);
            if (reflection)
                receive(reflection, sizeof(*reflection));
            ++created;
        }
        return ++serial;
    }
};
}
