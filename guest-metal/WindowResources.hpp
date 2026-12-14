#pragma once
#include "Window.h"
#include "reims_graphics_wire.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace jk {
class WindowResources {
    static constexpr uint64_t base = RGFX_CONTEXT_ALLOCATIONS_OFFSET;
    struct Binding {
        uint64_t id = 0, offset = 0, size = 0;
        bool managed = false;
    };
    static constexpr size_t smallCount = 8;
    static constexpr size_t layerCount = 4;
    static constexpr size_t bulkCount = 8;
    std::array<Binding, smallCount + layerCount + bulkCount> buffers{};
    std::array<uint64_t, 4> textures{};
    std::array<RgfxTextureFromBuffer, bulkCount> views{};
    std::array<uint64_t, 4> depths{};
    mutable std::mutex lock;
    const bool wide;

    static bool overlaps(uint64_t offset, uint64_t size, const Binding &b) {
        return b.id && offset < b.offset + b.size && b.offset < offset + size;
    }

public:
    static constexpr uint64_t alignment = 256;
    static constexpr uint64_t limit = 65536;
    static constexpr uint64_t surfaceBytes = 16 * 1024 * 1024;
    static constexpr uint64_t surfaceCount = layerCount;
    static constexpr uint64_t bulkStart = JK_WINDOW_SIZE + surfaceBytes * surfaceCount;
    static constexpr uint64_t bulkBytes = 1024 * 1024;
    static constexpr uint64_t privateBytes = bulkStart + bulkBytes * bulkCount;

    explicit WindowResources(bool privateSpace = false) : wide(privateSpace) {}

    uint64_t surfaceOffset(uint64_t size) const {
        if (!wide || size <= limit || size > surfaceBytes)
            return 0;
        std::lock_guard<std::mutex> guard(lock);
        for (uint64_t pos = JK_WINDOW_SIZE; pos < bulkStart; pos += surfaceBytes) {
            bool used = false;
            for (const auto &b : buffers)
                used |= overlaps(pos, size, b);
            if (!used)
                return pos;
        }
        return 0;
    }

    // 对齐后的最早可用区间。提交和完成环不参与分配。
    uint64_t fit(uint64_t size) const {
        std::lock_guard<std::mutex> guard(lock);
        auto large = [&]() -> uint64_t {
            for (size_t i = 0; i < bulkCount; ++i)
                if (!buffers[smallCount + layerCount + i].id)
                    return bulkStart + i * bulkBytes;
            return 0;
        };
        if (wide && size > limit && size <= bulkBytes)
            return large();
        if (!size || size > limit)
            return 0;
        bool free = false;
        for (size_t i=0; i<smallCount; ++i)
            free |= !buffers[i].id;
        if (!free)
            return wide && size == limit ? large() : 0;
        uint64_t at = JK_UPLOAD;
        while (at <= JK_WINDOW_SIZE - size) {
            uint64_t next = at;
            for (const auto &b : buffers) {
                if (overlaps(at, size, b))
                    next = (b.offset + b.size + alignment - 1) & ~(alignment - 1);
            }
            if (next == at)
                return at;
            at = next;
        }
        return wide && size == limit ? large() : 0;
    }

    uint64_t resolve(uint64_t id, uint64_t position, uint64_t size) const {
        std::lock_guard<std::mutex> guard(lock);
        for (const auto &b : buffers)
            if (id && b.id == id && size && position < b.size && size <= b.size - position &&
                !((position | size) & 3))
                return b.offset + position;
        return 0;
    }

    bool whole(uint64_t id, uint64_t bytes) const {
        std::lock_guard<std::mutex> guard(lock);
        for (const auto &b : buffers)
            if (id && id == b.id && bytes == b.size)
                return true;
        return false;
    }

    bool hasTexture(uint64_t id) const {
        std::lock_guard<std::mutex> guard(lock);
        for (auto texture : textures)
            if (id && id == texture)
                return true;
        return false;
    }

    bool hasView(uint64_t id) const {
        std::lock_guard<std::mutex> guard(lock);
        for (const auto &view : views)
            if (id && view.obj_id == id)
                return true;
        return false;
    }

    uint64_t managedOffset(uint64_t id, uint64_t offset, uint64_t length) const {
        std::lock_guard<std::mutex> guard(lock);
        for (const auto &b : buffers)
            if (id && b.id == id && b.managed && length && offset < b.size && length <= b.size-offset)
                return b.offset + offset;
        return 0;
    }

    bool hasDepth(uint64_t id) const {
        std::lock_guard<std::mutex> guard(lock);
        for (auto texture : depths)
            if (id && id == texture)
                return true;
        return false;
    }

    bool canCreateTexture(bool depth = false) const {
        std::lock_guard<std::mutex> guard(lock);
        for (auto texture : depth ? depths : textures)
            if (!texture)
                return true;
        return false;
    }

    bool track(uint32_t type, const void *data, uint32_t length) {
        std::lock_guard<std::mutex> guard(lock);
        if (type == RGFX_CMD_BUFFER_OVER_HOST_MEMORY) {
            RgfxBufferOverHostMemory msg{};
            if (length != sizeof(msg))
                return false;
            std::memcpy(&msg, data, sizeof(msg));
            if (!msg.obj_id || !msg.length || msg.region_offset < base + JK_UPLOAD ||
                msg.region_offset % alignment)
                return false;
            const auto offset = msg.region_offset - base;
            const bool regular = msg.length <= limit && offset <= JK_WINDOW_SIZE - msg.length;
            const bool surface = wide && msg.length > limit && msg.length <= surfaceBytes &&
                offset >= JK_WINDOW_SIZE && offset < bulkStart &&
                (offset - JK_WINDOW_SIZE) % surfaceBytes == 0;
            const bool bulk = wide && msg.length >= limit && msg.length <= bulkBytes &&
                offset >= bulkStart && offset < privateBytes && (offset - bulkStart) % bulkBytes == 0;
            if ((!regular && !surface && !bulk) ||
                (msg.options && !((regular || bulk) && wide && msg.options == 16)))
                return false;
            for (const auto &b : buffers)
                if (b.id == msg.obj_id || overlaps(offset, msg.length, b))
                    return false;
            if (bulk) {
                auto &b = buffers[smallCount + layerCount + (offset - bulkStart) / bulkBytes];
                if (b.id)
                    return false;
                b = {msg.obj_id, offset, msg.length, msg.options == 16};
                return true;
            }
            for (size_t i = surface ? smallCount : 0; i < (surface ? smallCount + layerCount : smallCount); ++i)
                if (!buffers[i].id) {
                    buffers[i] = {msg.obj_id, offset, msg.length, msg.options == 16};
                    return true;
                }
            return false;
        }
        if (type == RGFX_CMD_TEXTURE_FROM_BUFFER) {
            RgfxTextureFromBuffer msg{};
            if (!wide || length != sizeof(msg))
                return false;
            std::memcpy(&msg, data, sizeof(msg));
            for (const auto &view : views)
                if (view.obj_id == msg.obj_id)
                    return false;
            for (auto &view : views)
                if (!view.obj_id) {
                    view = msg;
                    return true;
                }
            return false;
        }
        if (type == RGFX_CMD_TEXTURE_CREATE) {
            RgfxTextureCreate msg{};
            if (length != sizeof(msg))
                return false;
            std::memcpy(&msg, data, sizeof(msg));
            for (auto id : textures)
                if (!msg.obj_id || id == msg.obj_id)
                    return false;
            for (auto id : depths)
                if (id == msg.obj_id)
                    return false;
            const bool depth = msg.desc.pixel_format == 250 || msg.desc.pixel_format == 252;
            for (auto &id : depth ? depths : textures)
                if (!id) {
                    id = msg.obj_id;
                    return true;
                }
            return false;
        }
        if (type == RGFX_CMD_OBJECT_DESTROY) {
            RgfxObjectDestroy msg{};
            if (length != sizeof(msg))
                return false;
            std::memcpy(&msg, data, sizeof(msg));
            for (auto &b : buffers)
                if (b.id == msg.obj_id)
                    b = {};
            for (auto &id : textures)
                if (id == msg.obj_id)
                    id = 0;
            for (auto &id : depths)
                if (id == msg.obj_id)
                    id = 0;
            for (auto &view : views)
                if (view.obj_id == msg.obj_id)
                    view = {};
        }
        return true;
    }
};
}
