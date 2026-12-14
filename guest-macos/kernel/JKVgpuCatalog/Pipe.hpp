#pragma once

#include "RgfxPipeNotifications.hpp"
#include "RgfxPipeTransactions.hpp"
#include "PostGamma.hpp"

// 沿用 Reims 的显示事务布局。通知标识只随这次提交返回，不写入历史。
class JKPipeState {
    RgfxPipeTransactions<2> queue{};
    uint32_t next = 0;
    uint32_t pending = 0;
    uint32_t completed[16]{};
    bool color = false;
    bool staged = false;
    uint32_t updating = 0;

    template<class T>
    static T field(const uint8_t *bytes, unsigned offset) {
        T value;
        __builtin_memcpy(&value, bytes + offset, sizeof(value));
        return value;
    }

public:
    enum class Status { Complete, Invalid, Unsupported, NotReady, ApplyGamma };
    JKPostGamma post{};
    enum : uint32_t {
        Plane = 1, Surface = 2, Notify = 4, Matrix = 8, Timestamp = 16,
        Options = 32, Image = 64, Other = 128, Gamma = 256
    };

    struct Description {
        uint64_t dirty;
        uint32_t flags;
        uint32_t id;
        uint64_t cookie;
    };

    uint32_t begin() {
        if (!++next)
            ++next;
        pending = next;
        completed[pending % 16] = 0;
        color = false;
        staged = false;
        updating = 0;
        return pending;
    }

    void refusedColor() { color = true; }

    JKPostGamma::Decode stage(const uint8_t *data, uint32_t bytes, uint32_t selector) {
        const auto result = post.decode(data, bytes, pending, selector);
        if (result == JKPostGamma::Decode::Stage)
            staged = true;
        else if (result != JKPostGamma::Decode::Ignored)
            refusedColor();
        return result;
    }

    Status applied(bool success) {
        if (!updating)
            return Status::Invalid;
        const auto id = updating;
        updating = 0;
        if (!success)
            return Status::Unsupported;
        completed[id % 16] = id;
        return Status::Complete;
    }

    Status unchanged() {
        if (!updating || !post.identity || !post.sourceLinear)
            return Status::Invalid;
        RgfxPipeTransactions<2>::Completion done{};
        if (!queue.nothingToShow(updating, 0, false, &done))
            return Status::NotReady;
        completed[done.id % 16] = done.id;
        updating = 0;
        return Status::Complete;
    }

    Status submit(const uint8_t *data, uint32_t bytes, Description &info, bool registered = false) {
        info = {};
        if (!data || (bytes != kRgfxPipeTransactionBytes && bytes != kRgfxPipeTransactionBytesShort))
            return Status::Invalid;
        info.dirty = field<uint64_t>(data, 0);
        const uint32_t id = field<uint32_t>(data, 0x10);
        const uint32_t type = field<uint32_t>(data, 0x18);
        const uint32_t surface = field<uint32_t>(data, 0x20);
        const uint64_t cookie = field<uint64_t>(data, 0x100);
        if (type)
            info.flags |= Plane;
        if (surface)
            info.flags |= Surface;
        if (type == 1 && surface)
            info.flags |= Image;
        if (rgfxPipeNotifies(cookie))
            info.flags |= Notify;
        if (info.dirty & 0x40)
            info.flags |= Matrix;
        if (info.dirty & 0x100)
            info.flags |= Timestamp;
        if (field<uint32_t>(data, 0x14))
            info.flags |= Options;
        if (color || staged)
            info.flags |= Gamma;
        for (uint32_t i = 0; i < bytes; ++i)
            if ((i < 0x10 || i >= 0x14) &&
                !(registered && i >= 0x100 && i < 0x108) && data[i]) {
                info.flags |= Other;
                break;
            }
        if (!id || id != pending)
            return Status::Invalid;
        pending = 0;
        if (cookie && !registered)
            return Status::Unsupported;
        const uint32_t changes = info.flags & ~Notify;
        if (info.dirty || (changes && !(changes == Gamma && staged && !color)))
            return Status::Unsupported;
        info.id = id;
        info.cookie = cookie;
        // 显示颜色单独等待 framebuffer 的实际返回。带新表面或通知的请求不能按空事务完成。
        if (changes == Gamma) {
            updating = id;
            return Status::ApplyGamma;
        }
        RgfxPipeTransactions<2>::Completion done{};
        if (!queue.nothingToShow(id, cookie, rgfxPipeNotifies(cookie), &done))
            return Status::NotReady;
        completed[done.id % 16] = done.id;
        return Status::Complete;
    }

    Status wait(uint32_t id) const {
        if (!id || id > next)
            return Status::Invalid;
        return id == completed[id % 16] ? Status::Complete : Status::NotReady;
    }
};
