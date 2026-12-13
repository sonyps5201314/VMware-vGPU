#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <xpc/xpc.h>
#include <array>
#include <cstring>
#include <memory>
#include <unistd.h>

namespace {
constexpr unsigned width = 511, height = 317, stride = 2112;
struct Layers {
    std::array<IOSurfaceRef, 2> images{};
    unsigned next = 0;

    ~Layers() {
        for (auto s : images)
            if (s)
                CFRelease(s);
    }

    bool paint(unsigned plane, unsigned frame) {
        auto &s = images[plane];
        if (!s) {
            NSDictionary *options = @{
                (__bridge NSString *)kIOSurfaceWidth: @(width),
                (__bridge NSString *)kIOSurfaceHeight: @(height),
                (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString *)kIOSurfaceBytesPerRow: @(stride),
                (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241)
            };
            s = IOSurfaceCreate((__bridge CFDictionaryRef)options);
        }
        if (!s || IOSurfaceGetBytesPerRow(s) != stride ||
            IOSurfaceGetAllocSize(s) < stride * height || IOSurfaceLock(s, 0, nullptr))
            return false;
        auto *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(s));
        if (base) {
            const int center = frame == 0 ? 110 : frame < 4 ? 254 : 396;
            for (int y = 0; y < int(height); ++y) {
                auto *line = base + y * stride;
                std::memset(line, 0xA5, stride);
                for (int x = 0; x < int(width); ++x) {
                    auto *p = line + x * 4;
                    if (plane == 0) {
                        const bool tile = ((x / 39) + (y / 31) + (frame >= 3)) & 1;
                        p[0] = tile ? 141 : 87;
                        p[1] = tile ? 105 : 39;
                        p[2] = frame >= 3 ? 66 : 18;
                        p[3] = 255;
                    } else {
                        const int dx = x - center, dy = y - 158;
                        const auto r2 = dx * dx + dy * dy;
                        p[0] = 39;
                        p[1] = 177;
                        p[2] = 252;
                        p[3] = r2 < 2704 ? 255 : r2 < 5776 ? 170 : r2 < 9604 ? 85 : 0;
                    }
                }
            }
        }
        return !IOSurfaceUnlock(s, 0, nullptr) && base;
    }

    bool update(uint64_t index, xpc_object_t reply) {
        if (index != next || index >= 5)
            return false;
        if ((!index || index == 3) && !paint(0, unsigned(index)))
            return false;
        if ((!index || index == 1 || index == 4) && !paint(1, unsigned(index)))
            return false;
        if (!index) {
            xpc_dictionary_set_value(reply, "background", IOSurfaceCreateXPCObject(images[0]));
            xpc_dictionary_set_value(reply, "overlay", IOSurfaceCreateXPCObject(images[1]));
        }
        xpc_dictionary_set_uint64(reply, "backgroundSeed", IOSurfaceGetSeed(images[0]));
        xpc_dictionary_set_uint64(reply, "overlaySeed", IOSurfaceGetSeed(images[1]));
        ++next;
        return true;
    }
};
}

int main() {
    xpc_main([](xpc_connection_t peer) {
        const auto layers = std::make_shared<Layers>();
        xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
            @autoreleasepool {
                if (xpc_get_type(message) != XPC_TYPE_DICTIONARY)
                    return;
                auto reply = xpc_dictionary_create_reply(message);
                if (!reply)
                    return;
                const auto index = xpc_dictionary_get_uint64(message, "frame");
                xpc_dictionary_set_bool(reply, "ready", layers->update(index, reply));
                xpc_connection_send_message(peer, reply);
            }
        });
        xpc_connection_resume(peer);
    });
}
