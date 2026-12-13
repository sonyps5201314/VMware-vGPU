#pragma once

#include "Window.h"
#include "WindowResources.hpp"
#include "reims_graphics_wire.h"
#include <algorithm>
#include <vector>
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
    const bool combine;
    RgfxRingHeader *sq, *cq;
    std::mutex wire, state;
    std::condition_variable work, replies;
    bool pending = false, closing = false, drained = false, opened = false;
    uint64_t serial = 2, uploads = 0, readbacks = 0, commands = 0, cpuBells = 0;
    uint64_t signals = 0, created = 0, released = 0, gpuNs = 0;
    uint64_t taken = 0, posted = 0;
    uint64_t groups = 0, grouped = 0, widest = 0;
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

    void upload(uint64_t src, uint64_t from, uint64_t n) {
        const auto at = resources.resolve(src, from, n);
        ensure(at, "上传缓冲区越界或已释放");
        const uint32_t header[] = {3, static_cast<uint32_t>(12 + n)};
        const auto offset = static_cast<uint32_t>(from);
        sendBytes(header, sizeof(header));
        sendBytes(&src, sizeof(src));
        sendBytes(&offset, sizeof(offset));
        sendBytes(window + at, n);
        ack(3);
        uploads += n;
    }

    void submit(const uint8_t *data, uint32_t length) {
        std::lock_guard<std::mutex> guard(wire);
        RgfxCommandBuffer cmd{};
        ensure(length >= sizeof(cmd), "命令截断");
        std::memcpy(&cmd, data, sizeof(cmd));
        const auto seq = commands + 1;
        ensure(opened && cmd.queue_obj_id == queue && cmd.header.seqno == seq &&
                   cmd.header.type == RGFX_CMD_COMMAND_BUFFER && cmd.header.size == length &&
                   cmd.op_bytes == length - sizeof(cmd),
               "命令头");
        // 每个 blit 编码器占一个栅栏槽，复用前多一条等待指令。
        uint16_t first = 0;
        ensure(length >= sizeof(cmd) + sizeof(first), "编码器标记截断");
        std::memcpy(&first, data + sizeof(cmd), sizeof(first));
        const bool render = first == RGFX_OP_ENCODER_BEGIN_RENDER;
        const bool draw = render && length == 968;
        ensure(!render || (length == 504 || draw), "渲染通道长度");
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
        uint64_t dst = 0, offset = 0, n = 0;
        if (op.tag == RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER) {
            RgfxBlitOpCopyBufferToBuffer copy{};
            ensure(op.len == sizeof(op) + sizeof(copy), "拷贝长度");
            std::memcpy(&copy, body, sizeof(copy));
            dst = copy.destination_buffer_obj_id;
            ensure(copy.source_buffer_obj_id != dst, "拷贝对象重合");
            offset = copy.destination_offset;
            n = copy.size;
            upload(copy.source_buffer_obj_id, copy.source_offset, n);
        } else if (textureWrite || op.tag == RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER) {
            uint64_t target = 0;
            if (textureWrite) {
                RgfxBlitOpCopyBufferToTexture update{};
                ensure(op.len == sizeof(op) + sizeof(update), "纹理写入长度");
                std::memcpy(&update, body, sizeof(update));
                target = update.destination_texture_obj_id;
                ensure(resources.hasTexture(target), "纹理写入对象");
                upload(update.source_buffer_obj_id, update.source_offset, update.source_bytes_per_image);
                body += sizeof(update);
                std::memcpy(&op, body, sizeof(op));
                body += sizeof(op);
            }
            RgfxBlitOpCopyTextureToBuffer read{};
            ensure(op.tag == RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER &&
                       op.len == sizeof(op) + sizeof(read) && !op.flags,
                   "纹理回读长度");
            std::memcpy(&read, body, sizeof(read));
            ensure(resources.hasTexture(read.source_texture_obj_id) &&
                       (!target || read.source_texture_obj_id == target), "纹理回读对象");
            dst = read.destination_buffer_obj_id;
            offset = read.destination_offset;
            n = read.destination_bytes_per_image;
        } else {
            RgfxBlitOpFillBuffer fill{};
            ensure(op.tag == RGFX_OP_BLIT_FILL_BUFFER && op.len == sizeof(op) + sizeof(fill),
                   "填充类型");
            std::memcpy(&fill, body, sizeof(fill));
            dst = fill.buffer_obj_id;
            offset = fill.range_location;
            n = fill.range_length;
        }
        const auto targetOffset = resources.resolve(dst, offset, n);
        ensure(targetOffset, "读回缓冲区越界或已释放");
        if (draw) {
            ensure(op.tag == RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER, "绘制后必须回读");
            // 通道头、渲染等待和管线绑定之后是顶点缓冲绑定。
            const auto vertexAt = sizeof(cmd) + 248 + 24 + 16;
            RgfxOpHeader vertex{};
            uint64_t id = 0;
            std::memcpy(&vertex, data + vertexAt, sizeof(vertex));
            ensure(vertex.tag == RGFX_OP_RENDER_SET_VERTEX_BUFFER && vertex.len == 32,
                   "绘制顶点绑定错误");
            std::memcpy(&id, data + vertexAt + sizeof(vertex), sizeof(id));
            upload(id, 0, 1040);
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
        receive(window + targetOffset, n);
        readbacks += n;
        gpuNs += done.gpu_end_ns - done.gpu_start_ns;
        ++commands;
        publish(done);
    }

    struct Region {
        uint64_t id = 0;
        uint32_t offset = 0;
        uint32_t pos = 0;
    };

    struct Blit {
        const uint8_t *bytes = nullptr;
        RgfxCommandBuffer cmd{};
        Region src, dst;
        uint32_t n = 0;

        bool overlaps(const Blit &other) const {
            auto conflict = [&](const Region &a, const Region &b) {
                return a.id && b.id && a.pos < b.pos + other.n && b.pos < a.pos + n;
            };
            return conflict(src, other.src) || conflict(src, other.dst) ||
                   conflict(dst, other.src) || conflict(dst, other.dst);
        }
    };

    Region locate(uint64_t id, uint64_t offset, uint64_t length) {
        uint64_t at = resources.resolve(id, offset, length);
        ensure(at && length <= bufferBytes, "批次访问越界");
        return {id, static_cast<uint32_t>(offset), static_cast<uint32_t>(at)};
    }

    bool readBlit(uint64_t cursor, uint64_t produced, uint64_t seq, Blit &job) {
        const auto at = cursor % sqSize;
        const auto left = std::min<uint64_t>(produced - cursor, sqSize - at);
        if (seq <= 8 || left < sizeof(job.cmd))
            return false;
        job.bytes = window + JK_SUBMIT + RGFX_RING_HEADER_SIZE + at;
        std::memcpy(&job.cmd, job.bytes, sizeof(job.cmd));
        const auto &header = job.cmd.header;
        if (header.type == RGFX_MSG_PAD || (header.size != 128 && header.size != 136))
            return false;
        ensure(header.size <= left && header.seqno == seq && header.type == RGFX_CMD_COMMAND_BUFFER &&
                   job.cmd.queue_obj_id == queue && job.cmd.op_bytes == header.size - sizeof(job.cmd),
               "批次命令头不符");
        RgfxOpHeader op{};
        constexpr size_t pos = sizeof(job.cmd) + 8 + 16;
        std::memcpy(&op, job.bytes + pos, sizeof(op));
        const auto *data = job.bytes + pos + sizeof(op);
        if (op.tag == RGFX_OP_BLIT_FILL_BUFFER && header.size == 128) {
            RgfxBlitOpFillBuffer fill{};
            std::memcpy(&fill, data, sizeof(fill));
            job.dst = locate(fill.buffer_obj_id, fill.range_location, fill.range_length);
            job.n = static_cast<uint32_t>(fill.range_length);
        } else if (op.tag == RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER && header.size == 136) {
            RgfxBlitOpCopyBufferToBuffer copy{};
            std::memcpy(&copy, data, sizeof(copy));
            job.src = locate(copy.source_buffer_obj_id, copy.source_offset, copy.size);
            job.dst = locate(copy.destination_buffer_obj_id, copy.destination_offset, copy.size);
            job.n = static_cast<uint32_t>(copy.size);
        } else {
            return false;
        }
        return true;
    }

    uint64_t submitReady(uint64_t produced) {
        std::lock_guard<std::mutex> guard(wire);
        std::array<Blit, 8> jobs{};
        size_t count = 0;
        uint64_t cursor = taken;
        size_t size = 0;
        while (count < jobs.size() && cursor < produced) {
            auto &job = jobs[count];
            if (!readBlit(cursor, produced, commands + count + 1, job))
                break;
            const size_t added = job.cmd.header.size + 8 + 24 + (job.src.id ? 20 + job.n : 0);
            if (size + added > 65536 ||
                std::any_of(jobs.begin(), jobs.begin() + count,
                            [&](const Blit &earlier) { return job.overlaps(earlier); }))
                break;
            size += added;
            cursor += job.cmd.header.size;
            ++count;
        }
        if (count < 2)
            return 0;

        // 沿用单条请求格式。只增加一个外层包头，方便与串行版本核对原始字节。
        std::vector<uint8_t> packet;
        packet.reserve(size);
        auto append = [&](const void *p, size_t n) {
            auto *begin = static_cast<const uint8_t *>(p);
            packet.insert(packet.end(), begin, begin + n);
        };
        for (size_t i = 0; i < count; ++i) {
            const auto &job = jobs[i];
            if (job.src.id) {
                const uint32_t uploadHeader[] = {3, job.n + 12};
                append(uploadHeader, sizeof(uploadHeader));
                append(&job.src.id, 8);
                append(&job.src.offset, 4);
                append(window + job.src.pos, job.n);
            }
            const uint32_t commandHeader[] = {5, job.cmd.header.size};
            const uint32_t queryHeader[] = {4, 16};
            append(commandHeader, sizeof(commandHeader));
            append(job.bytes, job.cmd.header.size);
            append(queryHeader, sizeof(queryHeader));
            append(&job.dst.id, 8);
            append(&job.dst.offset, 4);
            append(&job.n, 4);
        }
        ensure(packet.size() == size, "批次尺寸错误");
        request(8, packet.data(), static_cast<uint32_t>(size));
        for (size_t i = 0; i < count; ++i) {
            const auto &job = jobs[i];
            if (job.src.id) {
                ack(3);
                uploads += job.n;
            }
            RgfxCbComplete done{};
            receive(&done, sizeof(done));
            ensure(done.header.type == RGFX_EVT_CB_COMPLETE && done.header.size == sizeof(done) &&
                       done.header.seqno == commands + 1 && done.cb_obj_id == job.cmd.cb_obj_id &&
                       done.status == RGFX_CB_OK && !done.error_code &&
                       done.gpu_end_ns >= done.gpu_start_ns, "批次完成事件");
            receive(window + job.dst.pos, job.n);
            readbacks += job.n;
            gpuNs += done.gpu_end_ns - done.gpu_start_ns;
            ++commands;
            publish(done);
        }
        ++groups;
        grouped += count;
        widest = std::max<uint64_t>(widest, count);
        return cursor - taken;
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
                uint64_t n = 0;
                if (head[0] == RGFX_MSG_PAD) {
                    ensure(size == sqSize - at, "提交填充");
                } else {
                    if (combine && (size == 128 || size == 136) && produced - taken >= size + 128)
                        n = submitReady(produced);
                    if (!n)
                        submit(p, size);
                }
                taken += n ? n : size;
                __atomic_store_n(&sq->consumer, taken, __ATOMIC_RELEASE);
            }
        }
    }

  public:
    WindowResources resources;
    explicit WindowTransport(uint8_t *p, int in = STDIN_FILENO, int out = STDOUT_FILENO, bool batch = true)
        : window(p), input(in), output(out), combine(batch) {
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
            std::fprintf(stderr, "METAL_BATCH groups=%llu commands=%llu peak=%llu\n",
                         groups, grouped, widest);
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
                ++released;
            }
        } else {
            ensure(opened &&
                       (header.type == RGFX_CMD_BUFFER_OVER_HOST_MEMORY ||
                        header.type == RGFX_CMD_FENCE_CREATE || header.type == RGFX_CMD_TEXTURE_CREATE ||
                        (header.type == RGFX_CMD_LIBRARY_CREATE && n <= 8192) ||
                        (header.type == RGFX_CMD_RENDER_PIPELINE_CREATE && reflection && n == 512)),
                   "非预期对象");
            request(1, data, n);
            ack(1);
            if (reflection)
                receive(reflection, sizeof(*reflection));
            ++created;
        }
        ensure(resources.track(header.type, data, n), "资源映射登记错误");
        return ++serial;
    }
};
}
