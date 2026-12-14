#pragma once

#include "Window.h"
#include "WindowResources.hpp"
#include "reims_graphics_wire.h"
#include <IOSurface/IOSurface.h>
#include <algorithm>
#include <array>
#include <vector>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <os/log.h>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>

namespace jk {
// 大图层的逻辑偏移只对应进程内的私有缓冲。驱动映射大小保持 384 KiB。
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
    const bool compareReads;
    const bool pooled;
    std::vector<uint64_t> objects;
    struct SharedSurface {
        IOSurfaceRef surface = nullptr;
        uint64_t texture = 0, buffer = 0;
        uint32_t pitch = 0, seed = 0;
        bool current = false;
        bool target = false;

        void reset() {
            if (surface)
                CFRelease(surface);
            *this = {};
        }
    };
    std::array<SharedSurface, 4> surfaces{};
    struct Output {
        uint64_t texture = 0, buffer = 0;
        uint32_t width = 0, height = 0;
    };
    std::array<Output, 4> outputs{};
    bool retired = false;
    bool runtimeLibrary = false;
    RgfxRingHeader *sq, *cq;
    std::mutex wire, state;
    std::condition_variable work, replies;
    bool pending = false, closing = false, drained = false, opened = false;
    struct Disconnected {};
    struct Unsupported { const char *operation; };
    static void checkCommand(bool ok, const char *what) {
        if (!ok)
            throw Unsupported{what};
    }
    std::atomic<bool> lost{false};
    uint64_t failed = 0;
    uint64_t secondQueue = 0;
    uint64_t secondCommands = 0;
    uint64_t serial = 2, uploads = 0, readbacks = 0, commands = 0, cpuBells = 0;
    uint64_t signals = 0, created = 0, released = 0, gpuNs = 0;
    uint64_t wideReads = 0, wideBytes = 0;
    static constexpr uint32_t chunk = 512 * 1024;
    uint64_t taken = 0, posted = 0;
    uint64_t groups = 0, grouped = 0, widest = 0;
    std::thread worker;

    static void ensure(bool ok, const char *what) {
        if (!ok) {
            os_log_error(OS_LOG_DEFAULT, "JKGPU_TRANSPORT_ERROR operation=%{public}s", what);
            std::fprintf(stderr, "窗口传输失败 %s\n", what);
            _exit(6);
        }
    }

    bool trySend(const void *data, size_t length) {
        auto *bytes = static_cast<const uint8_t *>(data);
        while (length) {
            const auto n = write(output, bytes, length);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return false;
            length -= n;
            bytes += n;
        }
        return true;
    }

    bool tryReceive(void *data, size_t length) {
        auto *bytes = static_cast<uint8_t *>(data);
        while (length) {
            const auto n = read(input, bytes, length);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return false;
            length -= n;
            bytes += n;
        }
        return true;
    }

    void checkIO(bool ok, const char *operation) {
        if (!ok && pooled) {
            if (!lost.exchange(true)) {
                std::fprintf(stderr, "METAL_SESSION_LOST operation=%s\n", operation);
                shutdown(input, SHUT_RDWR);
            }
            throw Disconnected{};
        }
        ensure(ok, operation);
    }
    void sendBytes(const void *data, size_t length) { checkIO(trySend(data, length), "宿主写入"); }
    void receive(void *data, size_t length) { checkIO(tryReceive(data, length), "宿主回传"); }

    void request(uint32_t kind, const void *data, uint32_t n) {
        const uint32_t head[] = {kind, n};
        sendBytes(head, sizeof(head));
        if (n)
            sendBytes(data, n);
    }

    void ack(uint8_t expected) {
        uint8_t value = 0;
        receive(&value, 1);
        if (value != expected)
            os_log_error(OS_LOG_DEFAULT,"JKGPU_ACK expected=%{public}u received=%{public}u",
                         unsigned(expected),unsigned(value));
        checkIO(value == expected, "对象操作回执");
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

    struct Region {
        uint64_t id = 0;
        uint32_t offset = 0;
        uint32_t pos = 0;
        uint32_t length = 0;
    };

    struct Job {
        const uint8_t *bytes = nullptr;
        RgfxCommandBuffer cmd{};
        Region src, dst;
        const SharedSurface *offscreen = nullptr;
        bool managed = false;
        std::array<uint64_t, 4> sampled{};
        uint64_t texture = 0;

        bool overlaps(const Job &other) const {
            auto conflict = [](const Region &a, const Region &b) {
                return a.id && b.id && a.pos < b.pos + b.length && b.pos < a.pos + a.length;
            };
            return (texture && texture == other.texture) || conflict(src, other.src) ||
                   conflict(src, other.dst) || conflict(dst, other.src) || conflict(dst, other.dst);
        }
    };

    Region locate(uint64_t id, uint64_t offset, uint64_t length, bool textureRead = false) {
        uint64_t at = resources.resolve(id, offset, length);
        checkCommand(at && (length <= bufferBytes ||
               (textureRead && at >= JK_WINDOW_SIZE && at < WindowResources::bulkStart &&
                length <= WindowResources::surfaceBytes) ||
               (pooled && at >= WindowResources::bulkStart && length <= WindowResources::bulkBytes)),
               "缓冲区范围无效");
        return {id, static_cast<uint32_t>(offset), static_cast<uint32_t>(at),
                static_cast<uint32_t>(length)};
    }

    void sendUpload(uint64_t id, uint32_t offset, const uint8_t *bytes, uint32_t length) {
        ensure(length && (length <= bufferBytes || (pooled && length <= WindowResources::bulkBytes)) &&
               offset <= UINT32_MAX - length, "上传范围越界");
        while (length) {
            const auto n = std::min<uint32_t>(length, bufferBytes);
            const uint32_t header[] = {3, n + 12};
            sendBytes(header, sizeof(header));
            sendBytes(&id, sizeof(id));
            sendBytes(&offset, sizeof(offset));
            sendBytes(bytes, n);
            ack(3);
            bytes += n;
            offset += n;
            length -= n;
        }
    }

    // 仅在表面修改序号变化时复制一次。解除 IOSurface 读锁后才开始网络传输。
    void syncInput(uint64_t texture) {
        const auto it = std::find_if(surfaces.begin(), surfaces.end(),
            [texture](const SharedSurface &i) { return i.texture == texture; });
        ensure(it != surfaces.end() && it->surface && !it->target, "未登记的片元表面");
        auto &input = *it;
        const auto surface = input.surface;
        const auto height = IOSurfaceGetHeight(surface);
        const auto row = 4 * IOSurfaceGetWidth(surface);
        const auto stride = IOSurfaceGetBytesPerRow(surface);
        ensure(height && height <= 4096 && row && row <= input.pitch && stride >= row &&
               stride <= IOSurfaceGetAllocSize(surface) / height, "输入表面行距或范围无效");
        const auto dst = locate(input.buffer, 0, input.pitch * height, true);
        uint32_t seed = 0;
        ensure(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, &seed) == kIOReturnSuccess, "输入表面加锁失败");
        const auto *src = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surface));
        const bool copy = !input.current || seed != input.seed;
        if (copy && src) {
            for (size_t y = 0; y < height; ++y) {
                auto *line = window + dst.pos + y * input.pitch;
                std::memcpy(line, src + y * stride, row);
                std::memset(line + row, 0, input.pitch - row);
            }
        }
        ensure(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess && src,
               "输入表面解锁或读取失败");
        if (copy) {
            for (uint32_t at = 0; at < dst.length;) {
                const auto n = std::min<uint32_t>(bufferBytes, dst.length - at);
                sendUpload(input.buffer, at, window + dst.pos + at, n);
                at += n;
            }
            uploads += dst.length;
            input.seed = seed;
            input.current = true;
        }
        std::fprintf(stderr, "INPUT_SYNC index=%llu texture=%llu id=%u seed=%u upload=%u\n",
                     commands, texture, IOSurfaceGetID(surface), seed, copy ? dst.length : 0);
    }

    void writeSurface(const SharedSurface &binding, const Region &data) {
        auto surface = binding.surface;
        const auto height = IOSurfaceGetHeight(surface);
        const auto row = IOSurfaceGetWidth(surface) * 4;
        const auto stride = IOSurfaceGetBytesPerRow(surface);
        ensure(height && height <= 4096 && row && row <= binding.pitch && stride >= row &&
               stride <= IOSurfaceGetAllocSize(surface) / height &&
               data.id == binding.buffer && !data.offset && binding.pitch * height == data.length,
               "输出表面范围错误");
        ensure(IOSurfaceLock(surface, 0, nullptr) == kIOReturnSuccess, "输出表面加锁失败");
        auto *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surface));
        if (dst)
            for (size_t y = 0; y < height; ++y)
                std::memcpy(dst + y * stride, window + data.pos + y * binding.pitch, row);
        uint32_t seed = 0;
        ensure(IOSurfaceUnlock(surface, 0, &seed) == kIOReturnSuccess && dst, "写回表面失败");
        std::fprintf(stderr, "TARGET_SYNC index=%llu texture=%llu id=%u seed=%u bytes=%u\n",
                     commands, binding.texture, IOSurfaceGetID(surface), seed, data.length);
    }

    template<class T> static T field(const Job &job, size_t offset) {
        const size_t length = job.cmd.header.size;
        checkCommand(offset <= length && sizeof(T) <= length - offset, "命令字段截断");
        T value{};
        std::memcpy(&value, job.bytes + offset, sizeof(T));
        return value;
    }

    size_t layerDraws(Job &job, size_t at, uint64_t target) {
        std::array<uint64_t, 8> fragments{};
        std::array<uint64_t, 8> slots{};
        bool pipeline = false;
        unsigned draws = 0;
        for (;;) {
            const auto op = field<RgfxOpHeader>(job, at);
            checkCommand(!op.flags && op.len && op.len <= job.cmd.header.size - at, "合成操作截断");
            switch (op.tag) {
                case RGFX_OP_RENDER_SET_VIEWPORT:
                    checkCommand(op.len == 56, "视口尺寸错误");
                    break;
                case RGFX_OP_RENDER_SET_SCISSOR_RECT:
                    checkCommand(op.len == 40, "裁剪尺寸错误");
                    break;
                case RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE: {
                    const auto texture = field<uint64_t>(job, at + 8);
                    const auto slot = field<uint64_t>(job, at + 16);
                    checkCommand(op.len == 24 && slot < job.sampled.size() && texture &&
                                 !job.sampled[slot], "合成输入纹理无效");
                    if (texture != target) {
                        checkCommand(std::any_of(surfaces.begin(), surfaces.end(), [texture](const SharedSurface &s) {
                            return !s.target && s.surface && s.texture == texture;
                        }), "合成输入未登记");
                        job.sampled[slot] = texture;
                    }
                    break;
                }
                case RGFX_OP_RENDER_MEMORY_BARRIER_WITH_SCOPE:
                    checkCommand(op.len == 32, "合成屏障长度错误");
                    break;
                case RGFX_OP_RENDER_SET_FRAGMENT_SAMPLER_STATES:
                    checkCommand(op.len == 32, "片元采样器长度错误");
                    break;
                case RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE:
                    checkCommand(op.len == 16, "合成管线长度错误");
                    pipeline = true;
                    break;
                case RGFX_OP_RENDER_SET_FRAGMENT_BUFFER:
                case RGFX_OP_RENDER_SET_VERTEX_BUFFER: {
                    const auto id = field<uint64_t>(job, at + 8);
                    const auto offset = field<uint64_t>(job, at + 16);
                    const auto slot = field<uint64_t>(job, at + 24);
                    checkCommand(op.len == 32 && slot < slots.size() && !(offset & 3) &&
                                 resources.managedOffset(id, offset, 4), "合成缓冲绑定错误");
                    if (op.tag == RGFX_OP_RENDER_SET_VERTEX_BUFFER)
                        slots[slot] = id;
                    else
                        fragments[slot] = id;
                    break;
                }
                case RGFX_OP_RENDER_SET_FRAGMENT_BUFFER_OFFSET:
                case RGFX_OP_RENDER_SET_VERTEX_BUFFER_OFFSET: {
                    const auto &bound = op.tag == RGFX_OP_RENDER_SET_VERTEX_BUFFER_OFFSET ? slots : fragments;
                    const auto offset = field<uint64_t>(job, at + 8);
                    const auto slot = field<uint64_t>(job, at + 16);
                    checkCommand(op.len == 24 && slot < slots.size() && !(offset & 3) &&
                                 resources.managedOffset(bound[slot], offset, 4), "合成缓冲偏移无效");
                    break;
                }
                case RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES: {
                    const auto draw = field<RgfxOpDrawIndexedPrimitives>(job, at + 8);
                    const uint64_t width = draw.index_type ? 4 : 2;
                    checkCommand(pipeline && op.len == 48 && draw.index_type <= 1 &&
                                 draw.index_count <= bufferBytes / width && !(draw.index_buffer_offset % width) &&
                                 resources.managedOffset(draw.index_buffer_obj_id, draw.index_buffer_offset,
                                                         draw.index_count * width) && ++draws <= 128,
                                 "合成索引无效");
                    break;
                }
                case RGFX_OP_RENDER_UPDATE_FENCE:
                    checkCommand(draws && op.len == 24, "合成栅栏前缺少绘制");
                    return at;
                default:
                    throw Unsupported{"合成绘制操作未支持"};
            }
            at += op.len;
        }
    }

    // 无论逐条或批量，先构造同一份资源访问记录。目标缓冲区缺省表示本次只有 GPU 写入。
    Job decode(const uint8_t *data, uint32_t length, uint64_t seq) {
        Job job{};
        job.bytes = data;
        checkCommand(length >= sizeof(job.cmd), "命令头截断");
        std::memcpy(&job.cmd, data, sizeof(job.cmd));
        const auto &cmd = job.cmd;
        checkCommand(opened && (cmd.queue_obj_id == queue || (secondQueue && cmd.queue_obj_id == secondQueue)) &&
                   cmd.header.seqno == seq &&
                   cmd.header.type == RGFX_CMD_COMMAND_BUFFER && cmd.header.size == length &&
                   cmd.op_bytes == length - sizeof(cmd), "命令头");
        size_t at = sizeof(cmd);
        if (pooled && !cmd.op_bytes)
            return job;
        auto first = field<RgfxOpHeader>(job, at);
        if (first.tag == RGFX_OP_ENCODER_BEGIN_RENDER) {
            const auto pass = field<RgfxRenderPassDesc>(job, at + sizeof(first));
            if (pass.depth.texture_obj_id) {
                checkCommand(pooled && resources.hasDepth(pass.depth.texture_obj_id),
                             "深度附件尚未登记或已释放");
                job.managed = true;
            }
            const bool waits = field<RgfxOpHeader>(job, at + first.len).tag == RGFX_OP_RENDER_WAIT_FOR_FENCE;
            const auto start = at + first.len + (waits ? 24 : 0);
            const bool draw = field<RgfxOpHeader>(job,start).tag == RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE;
            size_t end = start;
            if (runtimeLibrary && field<RgfxOpHeader>(job, start).tag == RGFX_OP_RENDER_SET_VIEWPORT) {
                const auto color = field<RgfxRenderPassColorAttachment>(
                    job, at + sizeof(first) + sizeof(RgfxRenderPassDesc));
                end = layerDraws(job, start, color.texture_obj_id);
                job.managed = true;
            } else if (draw && runtimeLibrary) {
                const auto bind = field<RgfxOpHeader>(job, end);
                checkCommand(bind.len == 16 && !bind.flags, "绘制管线绑定错误");
                end += bind.len;
                uint32_t slots = 0;
                for (;;) {
                    const auto op = field<RgfxOpHeader>(job, end);
                    if (op.tag == RGFX_OP_RENDER_SET_DEPTH_STENCIL_STATE ||
                        op.tag == RGFX_OP_RENDER_SET_CULL_MODE ||
                        op.tag == RGFX_OP_RENDER_SET_FRONT_FACING_WINDING) {
                        checkCommand(!op.flags && op.len == 16, "光栅化状态长度错误");
                        end += op.len;
                        continue;
                    }
                    if (op.tag == RGFX_OP_RENDER_USE_RESOURCES ||
                        op.tag == RGFX_OP_RENDER_USE_RESOURCES_STAGES) {
                        const bool staged = op.tag == RGFX_OP_RENDER_USE_RESOURCES_STAGES;
                        const auto count = field<uint64_t>(job, end + 8);
                        const auto usage = field<uint64_t>(job, end + 16);
                        const size_t firstResource = staged ? 32 : 24;
                        checkCommand(!op.flags && count && count <= 8 && usage == 1 &&
                            op.len == firstResource + count*sizeof(RgfxResourceBinding) &&
                            (!staged || field<uint64_t>(job,end+24)==1), "间接资源范围或用途不支持");
                        for (uint64_t i=0; i<count; ++i) {
                            const auto ref=field<RgfxResourceBinding>(job,end+firstResource+i*sizeof(RgfxResourceBinding));
                            checkCommand(ref.kind == RGFX_RESOURCE_KIND_BUFFER && !ref.reserved_0c &&
                                resources.managedOffset(ref.obj_id,0,1),"间接资源不是有效的托管缓冲区");
                        }
                        end += op.len;
                        continue;
                    }
                    if (op.tag == RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE) {
                        const auto texture = field<uint64_t>(job, end + 8);
                        const auto slot = field<uint64_t>(job, end + 16);
                        checkCommand(!op.flags && op.len == 24 && slot < job.sampled.size() &&
                               texture && !job.sampled[slot], "片元表面绑定错误");
                        job.sampled[slot] = texture;
                        end += op.len;
                        continue;
                    }
                    if (op.tag != RGFX_OP_RENDER_SET_VERTEX_BUFFER)
                        break;
                    const auto id = field<uint64_t>(job, end + 8);
                    const auto offset = field<uint64_t>(job, end + 16);
                    const auto slot = field<uint64_t>(job, end + 24);
                    checkCommand(!op.flags && op.len == 32 && slot < 8 && !(slots & (1u << slot)) &&
                           !(offset & 3) && resources.managedOffset(id, offset, 4), "顶点缓冲位置错误");
                    slots |= 1u << slot;
                    end += op.len;
                }
                const auto primitive = field<RgfxOpHeader>(job, end);
                const bool indexed = primitive.tag == RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES ||
                                     primitive.tag == RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES_INSTANCES;
                const bool instanced = primitive.tag == RGFX_OP_RENDER_DRAW_PRIMITIVES_INSTANCES ||
                                       primitive.tag == RGFX_OP_RENDER_DRAW_INDEXED_PRIMITIVES_INSTANCES;
                checkCommand((indexed || instanced || primitive.tag == RGFX_OP_RENDER_DRAW_PRIMITIVES) &&
                             !primitive.flags && primitive.len == 32u + 16u*indexed + 8u*instanced,
                             "绘制命令格式错误");
                if (indexed) {
                    const auto indices = field<RgfxOpDrawIndexedPrimitives>(job,end+8);
                    const uint64_t width = indices.index_type ? 4 : 2;
                    checkCommand(indices.index_type <= 1 && indices.index_count <= bufferBytes / width &&
                                 !(indices.index_buffer_offset % width) &&
                                 resources.managedOffset(indices.index_buffer_obj_id, indices.index_buffer_offset,
                                                         width * indices.index_count),
                                 "索引缓冲类型、对齐或范围不符");
                }
                end += primitive.len;
                job.managed = true;
            } else if (draw) {
                end += 464;
            }
            end += 32;
            checkCommand(first.len == 248 && (end == length || end + 144 == length || end + 160 == length),
                   "渲染通道长度错误");
            const auto attachment = field<RgfxRenderPassColorAttachment>(
                job, at + sizeof(first) + sizeof(RgfxRenderPassDesc));
            job.texture = attachment.texture_obj_id;
            if (!resources.hasTexture(job.texture)) {
                const auto it = std::find_if(surfaces.begin(), surfaces.end(), [&](const SharedSurface &s) {
                    return s.target && s.texture == job.texture && s.surface;
                });
                checkCommand(end == length && it != surfaces.end(), "未绑定颜色附件或额外的表面操作");
                job.offscreen = &*it;
                job.dst = locate(it->buffer, 0, it->pitch * IOSurfaceGetHeight(it->surface), true);
            }
            if (draw && !runtimeLibrary) {
                const auto binding = start + 16;
                const auto op = field<RgfxOpHeader>(job, binding);
                checkCommand(op.tag == RGFX_OP_RENDER_SET_VERTEX_BUFFER && op.len == 32, "顶点绑定错误");
                job.src = locate(field<uint64_t>(job, binding + 8), field<uint64_t>(job, binding + 16), 1040);
            }
            if (end == length)
                return job;
            at = end;
            first = field<RgfxOpHeader>(job, at);
        }
        checkCommand(first.tag == RGFX_OP_ENCODER_BEGIN_BLIT && first.len == 8, "缺少拷贝编码器");
        at += sizeof(first);
        if (field<RgfxOpHeader>(job, at).tag == RGFX_OP_BLIT_WAIT_FOR_FENCE)
            at += 16;
        auto op = field<RgfxOpHeader>(job, at);
        if (pooled && !job.texture && op.tag == RGFX_OP_BLIT_UPDATE_FENCE && at + 24 == length)
            return job;
        if (op.tag == RGFX_OP_BLIT_COPY_BUFFER_TO_TEXTURE) {
            checkCommand(!job.texture && op.len == 112 && !op.flags, "纹理上传长度错误");
            const auto update = field<RgfxBlitOpCopyBufferToTexture>(job, at + sizeof(op));
            job.texture = update.destination_texture_obj_id;
            checkCommand(resources.hasTexture(job.texture), "纹理写入对象");
            job.src = locate(update.source_buffer_obj_id, update.source_offset, update.source_bytes_per_image);
            at += op.len;
            if (at + 24 == length)
                return job;
            op = field<RgfxOpHeader>(job, at);
        }
        checkCommand(!op.flags && at + op.len + 24 == length, "操作长度错误");
        const size_t body = at + sizeof(op);
        if (op.tag == RGFX_OP_BLIT_COPY_TEXTURE_TO_BUFFER) {
            const auto read = field<RgfxBlitOpCopyTextureToBuffer>(job, body);
            const bool view = resources.hasView(read.source_texture_obj_id);
            checkCommand(op.len == 112 && (view || resources.hasTexture(read.source_texture_obj_id)) &&
                       (!job.texture || read.source_texture_obj_id == job.texture), "纹理回读对象");
            job.managed |= view;
            job.texture = read.source_texture_obj_id;
            job.dst = locate(read.destination_buffer_obj_id, read.destination_offset,
                             read.destination_bytes_per_image, true);
        } else if (op.tag == RGFX_OP_BLIT_COPY_BUFFER_TO_BUFFER) {
            const auto copy = field<RgfxBlitOpCopyBufferToBuffer>(job, body);
            checkCommand(!job.texture && op.len == 48 && copy.source_buffer_obj_id != copy.destination_buffer_obj_id,
                   "拷贝对象或长度不符");
            job.src = locate(copy.source_buffer_obj_id, copy.source_offset, copy.size);
            job.dst = locate(copy.destination_buffer_obj_id, copy.destination_offset, copy.size);
        } else {
            checkCommand(!job.texture && op.tag == RGFX_OP_BLIT_FILL_BUFFER && op.len == 40, "填充类型错误");
            const auto fill = field<RgfxBlitOpFillBuffer>(job, body);
            job.dst = locate(fill.buffer_obj_id, fill.range_location, fill.range_length);
        }
        return job;
    }

    void complete(const Job &job, bool batch) {
        if (batch && job.src.id)
            ack(3);
        RgfxCbComplete done{};
        receive(&done, sizeof(done));
        ensure(done.header.type == RGFX_EVT_CB_COMPLETE && done.header.size == sizeof(done) &&
                   done.header.seqno == commands + 1 && done.cb_obj_id == job.cmd.cb_obj_id &&
                   done.status == RGFX_CB_OK && !done.error_code && done.gpu_end_ns >= done.gpu_start_ns,
               "宿主完成事件");
        if (job.dst.id) {
            if (batch) {
                ensure(job.dst.length <= bufferBytes, "批次中不接收大图层");
                receive(window + job.dst.pos, job.dst.length);
            } else {
                struct {
                    uint64_t id;
                    uint32_t at, size;
                } query{job.dst.id, job.dst.offset, 0};
                const bool wide = job.dst.length > bufferBytes;
                const bool stream = wide && !job.dst.offset && resources.whole(job.dst.id, job.dst.length) &&
                                    (!compareReads || commands % 4 == 1 || commands % 4 == 2);
                const auto start = std::chrono::steady_clock::now();
                unsigned operation = stream ? 9 : 4;
                if (stream) {
                    query.size = job.dst.length;
                    const auto it = std::find_if(outputs.begin(), outputs.end(), [&](const Output &o) {
                        return o.texture && o.texture == job.texture && o.buffer == job.dst.id;
                    });
                    if (it != outputs.end()) {
                        struct {
                            decltype(query) region;
                            uint64_t texture;
                            uint32_t width, height;
                        } output{query,it->texture,it->width,it->height};
                        static_assert(sizeof(output) == 32);
                        operation = 12;
                        request(operation, &output, sizeof(output));
                    } else {
                        request(operation, &query, sizeof(query));
                    }
                }
                for (uint32_t pos = 0; pos < job.dst.length;) {
                    query.at = job.dst.offset + pos;
                    query.size = std::min(chunk, job.dst.length - pos);
                    if (!stream)
                        request(4, &query, sizeof(query));
                    receive(window + job.dst.pos + pos, query.size);
                    if (job.dst.length > bufferBytes) {
                        ++wideReads;
                        wideBytes += query.size;
                    }
                    pos += query.size;
                }
                if (wide) {
                    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - start).count();
                    const auto requests = stream ? 1u : (job.dst.length + chunk - 1) / chunk;
                    std::fprintf(stderr, "LAYER_TRANSFER index=%llu op=%u requests=%u bytes=%u elapsed_us=%lld\n",
                                 commands, operation, requests, job.dst.length,
                                 static_cast<long long>(us));
                }
            }
        }
        // 客户端收到完成事件后，另一个进程即可锁定并读取共享表面。
        if (job.offscreen)
            writeSurface(*job.offscreen, job.dst);
        uploads += job.src.length;
        readbacks += job.dst.length;
        gpuNs += done.gpu_end_ns - done.gpu_start_ns;
        secondCommands += job.cmd.queue_obj_id != queue;
        ++commands;
        publish(done);
    }

    void submit(const uint8_t *data, uint32_t length) {
        std::lock_guard<std::mutex> guard(wire);
        const auto job = decode(data, length, commands + 1);
        for (auto texture : job.sampled)
            if (texture)
                syncInput(texture);
        if (job.src.id)
            sendUpload(job.src.id, job.src.offset, window + job.src.pos, job.src.length);
        request(5, data, length);
        complete(job, false);
    }

    bool readJob(uint64_t cursor, uint64_t produced, uint64_t seq, Job &job) {
        const auto at = cursor % sqSize;
        const auto available = std::min<uint64_t>(produced - cursor, sqSize - at);
        if (seq <= 8 || available < sizeof(RgfxCommandBuffer))
            return false;
        const auto *bytes = window + JK_SUBMIT + RGFX_RING_HEADER_SIZE + at;
        RgfxMsgHeader header{};
        std::memcpy(&header, bytes, sizeof(header));
        if (header.type == RGFX_MSG_PAD || header.size < 112)
            return false;
        ensure(header.size <= available && header.size % 8 == 0, "批次数据越界");
        try {
            job = decode(bytes, header.size, seq);
        } catch (const Unsupported &) {
            // 先送出有效前缀，轮到本条命令时才报告错误。
            return false;
        }
        return true;
    }

    uint64_t submitReady(uint64_t produced) {
        std::lock_guard<std::mutex> guard(wire);
        if (secondQueue)
            return 0;
        std::array<Job, 8> jobs{};
        size_t count = 0;
        uint64_t cursor = taken;
        size_t size = 0;
        while (count < jobs.size() && cursor < produced) {
            auto &job = jobs[count];
            if (!readJob(cursor, produced, commands + count + 1, job))
                break;
            const size_t added = job.cmd.header.size + 8 + (job.dst.id ? 24 : 0) + (job.src.id ? 20 + job.src.length : 0);
            if (job.managed || job.offscreen || job.dst.length > bufferBytes || size + added > 65536 ||
                std::any_of(jobs.begin(), jobs.begin() + count,
                            [&](const Job &earlier) { return job.overlaps(earlier); }))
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
                const uint32_t uploadHeader[] = {3, job.src.length + 12};
                append(uploadHeader, sizeof(uploadHeader));
                append(&job.src.id, 8);
                append(&job.src.offset, 4);
                append(window + job.src.pos, job.src.length);
            }
            const uint32_t commandHeader[] = {5, job.cmd.header.size};
            const uint32_t queryHeader[] = {4, 16};
            append(commandHeader, sizeof(commandHeader));
            append(job.bytes, job.cmd.header.size);
            if (job.dst.id) {
                append(queryHeader, sizeof(queryHeader));
                append(&job.dst.id, 8);
                append(&job.dst.offset, 4);
                append(&job.dst.length, 4);
            }
        }
        ensure(packet.size() == size, "批次尺寸错误");
        request(8, packet.data(), static_cast<uint32_t>(size));
        for (size_t i = 0; i < count; ++i)
            complete(jobs[i], true);
        ++groups;
        grouped += count;
        widest = std::max<uint64_t>(widest, count);
        return cursor - taken;
    }

    void failSubmission(const uint8_t *p, uint32_t size) {
        RgfxCommandBuffer cb{};
        ensure(size >= sizeof(cb), "失败的命令头截断");
        std::memcpy(&cb, p, sizeof(cb));
        ensure(cb.header.type == RGFX_CMD_COMMAND_BUFFER && cb.header.size == size,
               "失败的命令头不符");
        // 批次已交付的前缀不能重复回调。未完成的命令只交付错误，无回读、无 GPU 时间。
        if (cb.header.seqno <= commands)
            return;
        ensure(cb.header.seqno == commands + 1, "错误回执序号不连续");
        RgfxCbComplete done{};
        done.header.type = RGFX_EVT_CB_COMPLETE;
        done.header.size = sizeof(done);
        done.header.seqno = cb.header.seqno;
        done.cb_obj_id = cb.cb_obj_id;
        done.status = RGFX_CB_INTERNAL;
        done.error_code = MTLCommandBufferErrorInternal;
        ++commands;
        ++failed;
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
                uint64_t n = 0;
                if (head[0] == RGFX_MSG_PAD) {
                    ensure(size == sqSize - at, "提交填充");
                } else if (lost.load()) {
                    failSubmission(p, size);
                } else {
                    try {
                        if (combine && produced - taken >= size + 128)
                            n = submitReady(produced);
                        if (!n)
                            submit(p, size);
                    } catch (const Disconnected &) {
                        failSubmission(p, size);
                    } catch (const Unsupported &error) {
                        ensure(pooled, error.operation);
                        {
                            std::lock_guard<std::mutex> guard(wire);
                            std::fprintf(stderr, "METAL_UNSUPPORTED operation=%s\n", error.operation);
                            lost.store(true);
                            shutdown(input, SHUT_RDWR);
                        }
                        failSubmission(p, size);
                    }
                }
                taken += n ? n : size;
                __atomic_store_n(&sq->consumer, taken, __ATOMIC_RELEASE);
            }
        }
    }

  public:
    static constexpr uint32_t libraryLimit = 8 * 1024 * 1024;
    bool deviceLost() const { return lost.load(); }
    bool bindOutput(uint64_t texture, uint64_t buffer, uint32_t width, uint32_t height) {
        std::lock_guard<std::mutex> guard(wire);
        for (auto &o : outputs)
            if (!o.texture) {
                o = {texture,buffer,width,height};
                return true;
            }
        return false;
    }
    bool sampler(uint64_t id, const void *data, uint32_t n, void *reply, uint32_t *received) {
        std::lock_guard<std::mutex> guard(wire);
        if (!pooled || !opened || retired || lost.load())
            return false;
        try {
            request(1, data, n);
            RgfxSamplerState state{};
            receive(&state, sizeof(state));
            checkIO(state.header.type == RGFX_EVT_SAMPLER_STATE && state.header.size == sizeof(state) &&
                    state.header.seqno && !state.reserved_14, "采样器回执错误");
            if (state.status == RGFX_STATUS_OK) {
                objects.push_back(id);
                ++created;
            }
            std::memcpy(reply, &state, sizeof(state));
            *received = sizeof(state);
            return true;
        } catch (const Disconnected &) {
            return false;
        }
    }
    bool argumentLayout(const void *data, uint32_t n, void *dst, uint64_t length,
                        void *answer, uint32_t *received) {
        std::lock_guard<std::mutex> guard(wire);
        if (!pooled || !opened || lost.load() || retired || length > 65536)
            return false;
        try {
            request(10,data,n);
            RgfxComplete done{};
            receive(&done,sizeof(done));
            if (done.header.type != RGFX_EVT_COMPLETE || done.header.size != sizeof(done))
                return false;
            if (done.status == RGFX_STATUS_OK)
                receive(dst, length);
            else if (done.status == RGFX_STATUS_TOO_SMALL)
                receive(dst, sizeof(uint64_t));
            std::memcpy(answer,&done,sizeof(done));
            *received=sizeof(done);
            std::fprintf(stderr,"METAL_ARGUMENT_LAYOUT status=%u bytes=%llu\n",done.status,length);
            return true;
        } catch (const Disconnected &) {
            return false;
        }
    }
    WindowResources resources;
    bool canImport() {
        std::lock_guard<std::mutex> guard(wire);
        return pooled && std::any_of(surfaces.begin(), surfaces.end(), [](const SharedSurface &i) { return !i.surface; });
    }
    void importSurface(IOSurfaceRef surface, uint64_t texture, uint64_t buffer, size_t pitch, bool target) {
        std::lock_guard<std::mutex> guard(wire);
        auto it = std::find_if(surfaces.begin(), surfaces.end(), [](const SharedSurface &i) { return !i.surface; });
        ensure(it != surfaces.end() && surface && texture && buffer && pitch >= IOSurfaceGetWidth(surface)*4 &&
               pitch <= 16384, "表面输入登记失败");
        *it = {(IOSurfaceRef)CFRetain(surface), texture, buffer, static_cast<uint32_t>(pitch), 0, false, target};
    }
    void useRuntimeLibrary() {
        std::lock_guard<std::mutex> guard(wire);
        runtimeLibrary = true;
    }
    explicit WindowTransport(uint8_t *p, int in = STDIN_FILENO, int out = STDOUT_FILENO,
                             bool batch = true, bool privateSpace = false, bool compare = false)
        : window(p), input(in), output(out), combine(batch), compareReads(compare), pooled(privateSpace),
          resources(privateSpace) {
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
        for (auto &input : surfaces)
            input.reset();
    }

    uint8_t start(void *profile, size_t size, bool pooled = false) {
        uint8_t seed = 0;
        const uint32_t query[] = {7, 0};
        if (!trySend(pooled ? "JKMUX1\n" : "RGFX07\n", 7) || !tryReceive(&seed, 1) || !seed ||
            !trySend(query, sizeof(query)) || !tryReceive(profile, size))
            return 0;
        return seed;
    }

    bool wait(uint64_t last, uint64_t *now) {
        std::unique_lock<std::mutex> guard(state);
        replies.wait(guard, [&] { return signals != last || drained; });
        *now = signals;
        return signals != last;
    }

    // NSApplication 退出时窗口和队列可能仍被框架持有。仅在两个环都排空后，
    // 按创建顺序的逆序撤销远端对象。随后本地析构仍可使用序列化器，不再重复发送。
    bool retireAtExit() {
        std::lock_guard<std::mutex> guard(wire);
        if (!pooled || (!opened && objects.empty()))
            return false;
        if (lost.load()) {
            retired = true;
            return true;
        }
        ensure(!retired && drained && taken == sq->producer && posted == cq->consumer &&
               cq->completed_seqno == commands && created == released + objects.size(),
               "退出时队列未排空或资源账目不符");
        try {
            for (auto it = objects.rbegin(); it != objects.rend(); ++it) {
                request(2, &*it, sizeof(*it));
                ack(2);
                ++released;
            }
        } catch (const Disconnected &) {
            retired = true;
            return true;
        }
        retired = true;
        std::fprintf(stderr, "METAL_EXIT_RETAINED queue=%u objects=%zu\n", unsigned(opened), objects.size());
        return true;
    }

    uint64_t requestLocal(uint32_t n, const void *data, RgfxPipelineReflection *reflection,
                          uint32_t *status = nullptr) {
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
        if (!lost.load()) {
            try {
                return forward(n, data, reflection, status);
            } catch (const Disconnected &) {
                // 失去设备后仍须允许本地对象和完成线程退出。
            } catch (const Unsupported &error) {
                ensure(pooled, error.operation);
                RgfxMsgHeader rejected{};
                if (data && n >= sizeof(rejected))
                    std::memcpy(&rejected, data, sizeof(rejected));
                os_log_error(OS_LOG_DEFAULT,
                             "JKGPU_CONTROL_DECLINED operation=%{public}s type=%{public}u bytes=%{public}u",
                             error.operation, unsigned(rejected.type), n);
                lost.store(true);
                shutdown(input, SHUT_RDWR);
            }
        }
        if (n == UINT32_MAX) {
            ensure(drained && taken == sq->producer && posted == cq->consumer &&
                   cq->completed_seqno == commands, "设备丢失后队列未排空");
            std::fprintf(stderr, "METAL_ABORT completed=%llu errors=%llu\n", commands - failed, failed);
            return UINT64_MAX;
        }
        RgfxMsgHeader header{};
        ensure(data && n >= sizeof(header), "设备丢失后的控制消息截断");
        std::memcpy(&header, data, sizeof(header));
        if (header.type == RGFX_CMD_OBJECT_DESTROY)
            return ++serial;
        if (status)
            *status = RGFX_STATUS_REFUSED;
        return 0;
    }

  private:
    uint64_t forward(uint32_t n, const void *data, RgfxPipelineReflection *reflection, uint32_t *status) {
        if (n == UINT32_MAX) {
            ensure((!opened || retired) && drained && created == released && taken == sq->producer &&
                       posted == cq->consumer && cq->completed_seqno == commands,
                   "未完成清理");
            request(6, nullptr, 0);
            char pass[9];
            receive(pass, sizeof(pass));
            ensure(std::memcmp(pass, "RGFXPASS\n", 9) == 0, "退出确认");
            if (secondQueue)
                std::fprintf(stderr, "METAL_QUEUES primary=%llu secondary=%llu first_count=%llu second_count=%llu\n",
                             queue, secondQueue, commands - secondCommands, secondCommands);
            std::fprintf(
                stderr,
                "METAL_SERVICE commands=%llu created=%llu released=%llu upload=%llu readback=%llu "
                "bells=%llu interrupts=%llu submit_bytes=%llu complete_bytes=%llu gpu_ns=%llu\n",
                commands, created, released, uploads, readbacks, cpuBells, signals, taken, posted,
                gpuNs);
            std::fprintf(stderr, "METAL_BATCH groups=%llu commands=%llu peak=%llu\n",
                         groups, grouped, widest);
            if (wideReads)
                std::fprintf(stderr, "LAYER_READS blocks=%llu bytes=%llu chunk=%u\n",
                             wideReads, wideBytes, chunk);
            return commands;
        }
        RgfxMsgHeader header{};
        ensure(data && n >= sizeof(header), "控制消息");
        std::memcpy(&header, data, sizeof(header));
        ensure(header.size == n, "控制消息大小");
        ensure(!retired || header.type == RGFX_CMD_OBJECT_DESTROY, "退出后不能创建对象");
        if (header.type == RGFX_CMD_QUEUE_CREATE) {
            RgfxQueueCreate q{};
            ensure(n == sizeof(q), "创建队列");
            std::memcpy(&q, data, sizeof(q));
            ensure(q.submit_offset == base + JK_SUBMIT && !q.priority && !q.vector &&
                       q.complete_offset == base + JK_COMPLETE && q.submit_data_size == sqSize &&
                       q.complete_data_size == cqSize,
                   "队列布局");
            if (!opened) {
                ensure(q.obj_id == queue, "首条队列编号不符");
                opened = true;
            } else {
                ensure(pooled && !secondQueue && q.obj_id > queue, "没有可用的第二条队列");
                request(1, data, n);
                ack(1);
                secondQueue = q.obj_id;
                objects.push_back(secondQueue);
                ++created;
            }
        } else if (header.type == RGFX_CMD_BUFFER_DID_MODIFY_RANGE) {
            RgfxBufferDidModifyRange change{};
            checkCommand(opened && pooled && n == sizeof(change), "托管缓冲更新消息错误");
            std::memcpy(&change, data, sizeof(change));
            const auto pos = resources.managedOffset(change.obj_id, change.location, change.length);
            checkCommand(pos && change.length <= WindowResources::bulkBytes, "托管缓冲更新越界");
            sendUpload(change.obj_id, static_cast<uint32_t>(change.location), window + pos,
                       static_cast<uint32_t>(change.length));
            uploads += change.length;
        } else if (header.type == RGFX_CMD_OBJECT_DESTROY) {
            RgfxObjectDestroy d{};
            ensure(n == sizeof(d), "对象销毁");
            std::memcpy(&d, data, sizeof(d));
            if (d.obj_id == queue) {
                ensure(opened && drained, "队列尚未完成");
                opened = false;
            } else {
                if (pooled) {
                    for (auto &o : outputs)
                        if (o.texture == d.obj_id || o.buffer == d.obj_id)
                            o = {};
                    for (auto &input : surfaces)
                        if (input.texture == d.obj_id)
                            input.reset();
                    const auto it = std::find(objects.begin(), objects.end(), d.obj_id);
                    ensure(it != objects.end(), "未知或重复释放的对象");
                    objects.erase(it);
                }
                if (!retired) {
                    request(2, &d.obj_id, sizeof(d.obj_id));
                    ack(2);
                    ++released;
                }
            }
        } else {
            checkCommand(opened &&
                       (header.type == RGFX_CMD_BUFFER_OVER_HOST_MEMORY ||
                        header.type == RGFX_CMD_FENCE_CREATE || header.type == RGFX_CMD_TEXTURE_CREATE ||
                        (pooled && header.type == RGFX_CMD_TEXTURE_FROM_BUFFER &&
                         n == sizeof(RgfxTextureFromBuffer)) ||
                        (pooled && header.type == RGFX_CMD_DEPTH_STENCIL_CREATE &&
                         n == sizeof(RgfxDepthStencilCreate)) ||
                        (pooled && header.type == RGFX_CMD_TEXTURE_FROM_IOSURFACE &&
                         n == sizeof(RgfxTextureFromIOSurface) + sizeof(RgfxSurfaceFacts)) ||
                        (header.type == RGFX_CMD_LIBRARY_CREATE && n <= (pooled ? libraryLimit : 8192u)) ||
                        (header.type == RGFX_CMD_RENDER_PIPELINE_CREATE && reflection &&
                         (n == 512 || (pooled && n <= 16384)))),
                   "非预期对象");
            if (header.type == RGFX_CMD_LIBRARY_CREATE && n > 16384) {
                // 一条本地序列化消息分块传送。最后一块等待真实建库结果。
                for (uint32_t at = 0; at < n;) {
                    const auto bytes = std::min(n - at, 65536u);
                    const uint32_t part[] = {11, 8 + bytes, n, at};
                    sendBytes(part, sizeof(part));
                    sendBytes(static_cast<const uint8_t *>(data) + at, bytes);
                    at += bytes;
                    if (at != n)
                        ack(11);
                }
            } else {
                request(1, data, n);
            }
            if (pooled && header.type == RGFX_CMD_LIBRARY_CREATE) {
                uint8_t code = 0;
                receive(&code, 1);
                if (code == RGFX_STATUS_REFUSED && status) {
                    *status = code;
                    return ++serial;
                }
                ensure(code == 1, "着色器库回执错误");
            } else {
                ack(1);
            }
            if (reflection)
                receive(reflection, sizeof(*reflection));
            if (pooled) {
                static_assert(offsetof(RgfxBufferOverHostMemory, obj_id) == sizeof(header) &&
                              offsetof(RgfxObjectCreate, obj_id) == sizeof(header) &&
                              offsetof(RgfxTextureCreate, obj_id) == sizeof(header) &&
                              offsetof(RgfxTextureFromBuffer, obj_id) == sizeof(header) &&
                              offsetof(RgfxDepthStencilCreate, obj_id) == sizeof(header) &&
                              offsetof(RgfxTextureFromIOSurface, obj_id) == sizeof(header) &&
                              offsetof(RgfxLibraryCreate, obj_id) == sizeof(header) &&
                              offsetof(RgfxRenderPipelineCreate, obj_id) == sizeof(header));
                uint64_t id = 0;
                ensure(n >= sizeof(header) + sizeof(id), "对象消息截断");
                std::memcpy(&id, static_cast<const uint8_t *>(data) + sizeof(header), sizeof(id));
                objects.push_back(id);
            }
            ++created;
        }
        ensure(resources.track(header.type, data, n), "资源映射登记错误");
        return ++serial;
    }
};
}
