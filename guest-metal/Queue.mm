#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <CommonCrypto/CommonDigest.h>
#import "RgfxBuffer.h"
#import "RgfxTexture.h"
#import "RgfxLibrary.h"
#import "RgfxRenderPipelineState.h"
#import "RgfxCommandObjects.h"
#include "RgfxObjectModel.hpp"
#include "RgfxCompletionThread.hpp"
#include "RgfxReplyReader.hpp"
#include "RgfxRingWriter.hpp"
#include "RgfxSerializer.hpp"
#include "MappedWindow.h"
#include "WindowTransport.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr size_t capacity = 65536;
constexpr unsigned rounds = 192;
constexpr unsigned drawStart = 96, drawFrames = 64, textureFrames = drawStart + drawFrames;
constexpr unsigned clearPhase = 80;
constexpr uint8_t metal[] = {
#include "build/Paint.inc"
};

void require(bool success, const char *where) {
    if (!success) {
        std::fprintf(stderr, "Metal 客户端失败 %s\n", where);
        _exit(2);
    }
}

void transfer(void *data, size_t n, bool sending) {
    auto *p = static_cast<unsigned char *>(data);
    while (n) {
        ssize_t done = sending ? write(STDOUT_FILENO, p, n) : read(STDOUT_FILENO, p, n);
        if (done < 0 && errno == EINTR)
            continue;
        require(done > 0, "设备服务已断开");
        p += done;
        n -= done;
    }
}

struct Connection {
    std::mutex lock;
    bool present = false;
    jk::WindowTransport *local = nullptr;
    RgfxPipelineReflection reflection{};
    uint64_t request(uint32_t length, const void *message = nullptr) {
        std::lock_guard<std::mutex> guard(lock);
        RgfxMsgHeader header{};
        if (message && length >= sizeof(header))
            std::memcpy(&header, message, sizeof(header));
        auto *reply = header.type == RGFX_CMD_RENDER_PIPELINE_CREATE ? &reflection : nullptr;
        if (local)
            return local->requestLocal(length, message, reply);
        transfer(&length, sizeof(length), true);
        if (!length)
            return 0;
        if (message)
            transfer(const_cast<void *>(message), length, true);
        uint64_t answer = 0;
        transfer(&answer, sizeof(answer), false);
        require(answer != 0, "设备拒绝请求");
        if (reply)
            transfer(reply, sizeof(*reply), false);
        return answer;
    }
};

bool control(void *ctx, const void *message, uint32_t n, uint64_t *seq, uint32_t *status) {
    const auto value = static_cast<Connection *>(ctx)->request(n, message);
    if (seq)
        *seq = value;
    if (status)
        *status = RGFX_STATUS_OK;
    return true;
}

void ring(void *ctx, uint32_t) { static_cast<Connection *>(ctx)->request(0); }

struct Counters {
    std::atomic<unsigned> completed{0};
    std::atomic<unsigned> scheduled{0};
    std::atomic<unsigned> errors{0};
    std::atomic<uint64_t> gpuNs{0};
    dispatch_semaphore_t pairReady = dispatch_semaphore_create(0);
};

struct Notifications {
    int fd;
    std::atomic<uint64_t> received{0};
    jk::WindowTransport *local = nullptr;

    static RgfxCompletionThread::WaitResult wait(void *ctx, uint64_t last, uint64_t *now) {
        auto *self = static_cast<Notifications *>(ctx);
        if (self->local) {
            if (!self->local->wait(last, now))
                return RgfxCompletionThread::kStop;
            self->received.store(*now);
            return RgfxCompletionThread::kWoke;
        }
        uint8_t signals[128];
        ssize_t n = read(self->fd, signals, sizeof(signals));
        if (n < 0 && errno == EINTR)
            return RgfxCompletionThread::kRetry;
        if (n <= 0)
            return RgfxCompletionThread::kStop;
        self->received += n;
        *now = last + n;
        return RgfxCompletionThread::kWoke;
    }
};

void track(id<MTLCommandBuffer> command, Counters *counts, unsigned index, const void *actual = nullptr,
           const void *expected = nullptr) {
    [command addScheduledHandler:^(id<MTLCommandBuffer> cb) {
      if (counts->scheduled.fetch_add(1) != index || cb.error)
          counts->errors++;
    }];
    [command addCompletedHandler:^(id<MTLCommandBuffer> cb) {
      if (counts->completed.fetch_add(1) != index || counts->scheduled.load() <= index ||
          cb.status != MTLCommandBufferStatusCompleted || cb.error)
          counts->errors++;
      const double delta = cb.GPUEndTime - cb.GPUStartTime;
      if (cb.GPUStartTime <= 0 || !std::isfinite(delta) || delta < 0)
          counts->errors++;
      else
          counts->gpuNs += std::llround(delta * 1e9);
      if (expected) {
          if (std::memcmp(expected, actual, capacity) != 0)
              counts->errors++;
          dispatch_semaphore_signal(counts->pairReady);
      }
    }];
}

struct Rect {
    unsigned x, y, width, height;
};

Rect updateRect(unsigned i) {
    if (i >= drawStart || (i >= clearPhase && i % 2 == 0))
        return {};
    if (i < clearPhase && i % 29 == 0)
        return {0, 0, 128, 128};
    if (i < clearPhase && i % 5 == 0)
        return {};
    if (i == 1)
        return {127, 127, 1, 1};
    if (i == 2)
        return {0, 17, 128, 1};
    if (i == 3)
        return {22, 0, 1, 128};
    unsigned w = 1 + i * 5 % 63, h = 1 + i * 11 % 37;
    return {i * 31 % (129 - w), i * 53 % (129 - h), w, h};
}

void checkSurface(IOSurfaceRef surface, const void *pixels, const void *expected, CC_SHA256_CTX &sha) {
    const auto stride = IOSurfaceGetBytesPerRow(surface);
    require(stride >= 512 && stride <= IOSurfaceGetAllocSize(surface) / 128, "IOSurface 行距");
    require(IOSurfaceLock(surface, 0, nullptr) == 0, "IOSurface 写锁");
    auto *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surface));
    require(dst != nullptr, "IOSurface 写入基址");
    for (unsigned row = 0; row < 128; ++row)
        std::memcpy(dst + stride * row, static_cast<const uint8_t *>(pixels) + 512 * row, 512);
    require(IOSurfaceUnlock(surface, 0, nullptr) == 0, "IOSurface 写解锁");
    require(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == 0, "IOSurface 读锁");
    auto *src = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surface));
    require(src != nullptr, "IOSurface 读取基址");
    for (unsigned row = 0; row < 128; ++row) {
        require(std::memcmp(src + stride * row, static_cast<const uint8_t *>(expected) + 512 * row,
                            512) == 0,
                "IOSurface 像素差异");
        require(CC_SHA256_Update(&sha, src + stride * row, 512) == 1, "IOSurface 摘要更新");
    }
    require(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr) == 0, "IOSurface 读解锁");
}

id<MTLRenderPipelineState> makePaint(id<MTLLibrary> library, RgfxSerializer &serializer,
                                     const RgfxPipelineReflection &reflection) {
    auto *desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = [library newFunctionWithName:@"cover"];
    desc.fragmentFunction = [library newFunctionWithName:@"paint"];
    require(desc.vertexFunction && desc.fragmentFunction, "查找 cover 和 paint");
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError *error = nil;
    auto *state = [RgfxRenderPipelineState renderPipelineStateWithDescriptor:desc
                                                                      device:nil
                                                                  serializer:&serializer
                                                                       error:&error];
    require(state && !error, "创建绘制管线");
    auto answer = reflection;
    require(answer.header.type == RGFX_EVT_PIPELINE_REFLECTION && answer.header.size == sizeof(answer) &&
                answer.header.seqno && answer.obj_id == state.rgfxObjId &&
                answer.kind == RGFX_PIPELINE_KIND_RENDER && answer.status == RGFX_PIPELINE_OK,
            "宿主管线反射回复错误");
    // 设备服务还会发送块授权等控制命令，控制环序号与客体客户端的请求序号独立。
    answer.header.seqno = state.rgfxSeqno;
    RgfxReplyReader replies;
    [state rgfxRegisterWithReplyReader:&replies];
    replies.deliver(&answer, sizeof(answer));
    require(!state.rgfxRefused && state.gpuResourceID._impl == answer.gpu_resource_id &&
                state.maxTotalThreadsPerThreadgroup == answer.max_total_threads_per_threadgroup,
            "管线反射与 Metal 对象不一致");
    std::fprintf(stderr, "METAL_PIPELINE library_bytes=%zu object=%llu resource=%llu threads=%llu\n",
                 sizeof(metal), answer.obj_id, answer.gpu_resource_id, answer.max_total_threads_per_threadgroup);
    return state;
}

void drawPaint(id<MTLRenderCommandEncoder> render, id<MTLRenderPipelineState> pipeline,
               id<MTLBuffer> src, uint8_t value, uint8_t *expected) {
    const unsigned x = 24 + value % 81, y = 24 + static_cast<uint8_t>((value << 3) | (value >> 5)) % 81;
    const Rect areas[] = {{0, 0, x, y}, {x, 0, 128 - x, y}, {0, y, x, 128 - y}, {x, y, 128 - x, 128 - y}};
    const uint8_t rgba[][4] = {{value, 47, 229, 255}, {196, value, 33, 255}, {55, 199, value, 255},
                               {static_cast<uint8_t>(255 - value), 32, 111, 255}};
    auto *data = static_cast<uint8_t *>(src.contents);
    const float depth = 0.5f;
    std::memcpy(data, &depth, sizeof(depth));
    [render setRenderPipelineState:pipeline];
    [render setVertexBuffer:src offset:0 atIndex:0];
    for (unsigned k = 0; k < 4; ++k) {
        const unsigned offset = 256 * (k + 1);
        const auto &c = rgba[k];
        const float color[] = {c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, 1.f};
        std::memcpy(data + offset, color, sizeof(color));
        [render setFragmentBuffer:src offset:offset atIndex:0];
        const auto &r = areas[k];
        const MTLScissorRect clip = {r.x, r.y, r.width, r.height};
        [render setScissorRect:clip];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        const uint8_t bgra[] = {c[2], c[1], c[0], c[3]};
        for (unsigned row = r.y; row < r.y + r.height; ++row)
            for (unsigned col = r.x; col < r.x + r.width; ++col)
                std::memcpy(expected + 512 * row + 4 * col, bgra, sizeof(bgra));
    }
}

void pumpWindow(double seconds) {
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:seconds];
    do {
        NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:limit
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event)
            [NSApp sendEvent:event];
        [NSApp updateWindows];
    } while (limit.timeIntervalSinceNow > 0);
}

NSWindow *paintWindow() {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    NSScreen *screen = NSScreen.mainScreen;
    require(screen && screen.frame.size.width >= 256 && screen.frame.size.height >= 256, "图形会话屏幕");
    NSRect frame = NSMakeRect(std::floor(NSMidX(screen.frame) - 128),
                              std::floor(NSMidY(screen.frame) - 128), 256, 256);
    auto *window = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless
                                                 backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    window.opaque = YES;
    window.hasShadow = NO;
    window.ignoresMouseEvents = YES;
    window.level = NSFloatingWindowLevel;
    window.contentView.wantsLayer = YES;
    CALayer *layer = [CALayer layer];
    layer.frame = window.contentView.bounds;
    layer.magnificationFilter = kCAFilterNearest;
    layer.minificationFilter = kCAFilterNearest;
    [window.contentView.layer addSublayer:layer];
    [window orderFrontRegardless];
    return window;
}

void presentFrame(NSWindow *window, IOSurfaceRef surface, unsigned i) {
    auto *layer = window.contentView.layer.sublayers.lastObject;
    require(layer && window.visible, "无法显示测试窗口");
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.contents = (__bridge id)surface;
    [CATransaction commit];
    [CATransaction flush];
    pumpWindow(0.25);
    NSRect rect = window.frame;
    CGFloat scale = window.backingScaleFactor;
    std::fprintf(stderr, "METAL_PRESENT frame=%u x=%.0f y=%.0f size=%.0f surface=%u\n", i,
                 (NSMinX(rect) - NSMinX(window.screen.frame)) * scale,
                 (NSMaxY(window.screen.frame) - NSMaxY(rect)) * scale, NSWidth(rect) * scale,
                 IOSurfaceGetID(surface));
    std::fflush(stderr);
    pumpWindow(1.25);
    layer.contents = nil;
    [CATransaction flush];
    pumpWindow(0.05);
}

void exerciseTexture(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst,
                     RgfxSerializer &serializer, uint8_t seed, Counters &counts, Connection &connection) {
    MTLTextureDescriptor *desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:128
                                                          height:128
                                                       mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> tex = [RgfxTexture textureWithDescriptor:desc
                                                       heap:0
                                                 heapOffset:0
                                                     device:nil
                                                 serializer:&serializer];
    require(tex && tex.width == 128 && tex.height == 128 && tex.storageMode == MTLStorageModePrivate &&
                tex.pixelFormat == MTLPixelFormatBGRA8Unorm,
            "BGRA8 纹理创建");
    uint32_t status = 0;
    __attribute__((objc_precise_lifetime)) id<MTLLibrary> library =
        [RgfxLibrary libraryWithData:metal length:sizeof(metal) key:nullptr device:nil
                         serializer:&serializer status:&status];
    require(library && status == RGFX_STATUS_OK, "加载 Metal 着色器库");
    auto pipeline = makePaint(library, serializer, connection.reflection);
    NSWindow *window = nil;
    NSDictionary *attrs = @{
        (__bridge NSString *)kIOSurfaceWidth : @128,
        (__bridge NSString *)kIOSurfaceHeight : @128,
        (__bridge NSString *)kIOSurfaceBytesPerElement : @4,
        (__bridge NSString *)kIOSurfaceBytesPerRow : @512,
        (__bridge NSString *)kIOSurfacePixelFormat : @(0x42475241)
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)attrs);
    require(surface && IOSurfaceGetWidth(surface) == 128 && IOSurfaceGetHeight(surface) == 128 &&
                IOSurfaceGetPixelFormat(surface) == 0x42475241,
            "IOSurface 创建");
    std::array<uint8_t, capacity> expected{};
    auto *input = static_cast<uint8_t *>(src.contents);
    unsigned uploaded = 0, unchanged = 0, clears = 0, surfaceReads = 0;
    CC_SHA256_CTX sha{};
    require(CC_SHA256_Init(&sha) == 1, "IOSurface 摘要初始化");
    for (unsigned i = 0; i < textureFrames; ++i)
        @autoreleasepool {
            const auto r = updateRect(i);
            unsigned stride = (r.width * 4 + 255) & ~255u;
            // 以非零值填满行尾，下次不上传时也覆盖输入区，检查私有纹理能否保留未变内容。
            std::memset(input, 0xa5 ^ i, capacity);
            std::memset(dst.contents, 0xcc, capacity);
            for (unsigned y = 0; y < r.height; ++y)
                for (unsigned x = 0; x < r.width; ++x) {
                    const unsigned u = r.x + x, v = r.y + y;
                    auto *pixel = input + y * stride + x * 4;
                    pixel[0] = seed + u * 3 + i * 17;
                    pixel[1] = v * 5 + i * 31;
                    pixel[2] = (u ^ v ^ seed) + i * 7;
                    pixel[3] = 255 - ((u + v + i) % 64);
                    std::memcpy(expected.data() + v * 512 + u * 4, pixel, 4);
                }
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            const bool draw = i >= drawStart;
            const bool clear = draw || (i >= clearPhase && i % 2 == 0);
            if (clear) {
                const auto red = static_cast<uint8_t>(seed + i * 17);
                const auto green = static_cast<uint8_t>(seed * 3 + i * 5);
                const auto blue = static_cast<uint8_t>(seed ^ i);
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.renderTargetWidth = 128;
                pass.renderTargetHeight = 128;
                pass.renderTargetArrayLength = 1;
                pass.defaultRasterSampleCount = 1;
                auto *color = pass.colorAttachments[0];
                color.texture = tex;
                color.loadAction = MTLLoadActionClear;
                color.storeAction = MTLStoreActionStore;
                color.clearColor = MTLClearColorMake(red / 255.0, green / 255.0, blue / 255.0, 1);
                id<MTLRenderCommandEncoder> render = [cmd renderCommandEncoderWithDescriptor:pass];
                require(render != nil, "创建颜色附件渲染通道");
                for (size_t j = 0; j < capacity; j += 4) {
                    expected[j] = blue;
                    expected[j + 1] = green;
                    expected[j + 2] = red;
                    expected[j + 3] = 255;
                }
                if (draw)
                    drawPaint(render, pipeline, src, seed + (i - drawStart) * 37, expected.data());
                [render endEncoding];
                ++clears;
            }
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            require(blit != nil, "纹理拷贝编码器");
            if (r.width) {
                [blit copyFromBuffer:src
                           sourceOffset:0
                      sourceBytesPerRow:stride
                    sourceBytesPerImage:stride * r.height
                             sourceSize:MTLSizeMake(r.width, r.height, 1)
                              toTexture:tex
                       destinationSlice:0
                       destinationLevel:0
                      destinationOrigin:MTLOriginMake(r.x, r.y, 0)];
                uploaded += stride * r.height;
            } else if (!clear)
                ++unchanged;
            [blit copyFromTexture:tex
                             sourceSlice:0
                             sourceLevel:0
                            sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:MTLSizeMake(128, 128, 1)
                                toBuffer:dst
                       destinationOffset:0
                  destinationBytesPerRow:512
                destinationBytesPerImage:capacity];
            [blit endEncoding];
            const unsigned index = 2 * rounds + i;
            track(cmd, &counts, index, dst.contents, expected.data());
            [cmd commit];
            require(dispatch_semaphore_wait(counts.pairReady,
                                            dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
                    "纹理回调超时");
            [cmd waitUntilCompleted];
            require(!counts.errors && counts.completed == index + 1 && counts.scheduled == index + 1,
                    "纹理回读或回调错误");
            checkSurface(surface, dst.contents, expected.data(), sha);
            ++surfaceReads;
            if (connection.present && draw && (i - drawStart) % 21 == 0) {
                if (!window)
                    window = paintWindow();
                presentFrame(window, surface, i);
            }
        }
    [window close];
    CFRelease(surface);
    unsigned char hash[CC_SHA256_DIGEST_LENGTH]{};
    require(CC_SHA256_Final(hash, &sha) == 1, "IOSurface 摘要计算");
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1] = {};
    for (size_t j = 0; j < sizeof(hash); ++j)
        std::snprintf(hex + 2 * j, 3, "%02x", hash[j]);
    std::fprintf(stderr, "METAL_IOSURFACE sha256=%s\n", hex);
    std::fprintf(stderr,
                 "METAL_TEXTURE frames=%u unchanged=%u upload=%u checked=%zu surface_reads=%u clears=%u\n",
                 textureFrames, unchanged, uploaded, capacity * textureFrames, surfaceReads, clears);
}

void exercise(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst,
              RgfxSerializer &serializer, uint8_t seed, Connection &connection) {
    require(queue && src && dst && src.contents && dst.contents, "Metal 对象创建");
    require(dst.length == capacity && src.length == capacity, "资源大小");
    std::array<uint8_t, capacity> expected;
    auto *input = static_cast<uint8_t *>(src.contents);
    for (size_t i = 0; i < capacity; ++i)
        input[i] = (i * 37 + i / 257) ^ seed;
    Counters counts;
    for (unsigned i = 0; i < rounds; ++i)
        @autoreleasepool {
            const uint8_t value = seed + i;
            const size_t from = (i * 157 % 4096) * 4;
            const size_t to = (i * 41 % 4096) * 4;
            const size_t n = 1024 + i * 4;
            input[from + 9] ^= value;
            expected.fill(value);
            std::memcpy(expected.data() + to, input + from, n);

            id<MTLCommandBuffer> first = [queue commandBuffer];
            id<MTLBlitCommandEncoder> fill = [first blitCommandEncoder];
            require(fill != nil, "填充编码器");
            [fill fillBuffer:dst range:NSMakeRange(0, capacity) value:value];
            [fill endEncoding];
            track(first, &counts, 2 * i);
            [first commit];

            id<MTLCommandBuffer> second = [queue commandBuffer];
            id<MTLBlitCommandEncoder> copy = [second blitCommandEncoder];
            require(copy != nil, "拷贝编码器");
            [copy copyFromBuffer:src sourceOffset:from toBuffer:dst destinationOffset:to size:n];
            [copy endEncoding];
            track(second, &counts, 2 * i + 1, dst.contents, expected.data());
            [second commit];
            // 等完成回调通知后才调用 waitUntilCompleted，避免等待线程代为消费完成环。
            require(dispatch_semaphore_wait(counts.pairReady,
                                            dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
                    "后台完成回调超时");
            [second waitUntilCompleted];
            [first waitUntilCompleted];
            require(counts.errors == 0 && counts.completed == 2 * i + 2 &&
                        counts.scheduled == 2 * i + 2,
                    "回调顺序或状态");
            require(std::memcmp(expected.data(), dst.contents, capacity) == 0, "共享缓冲区数据不一致");
        }
    exerciseTexture(queue, src, dst, serializer, seed, counts, connection);
    std::fprintf(stderr, "METAL_QUEUE rounds=%u scheduled=%u completed=%u checked=%zu gpu_ns=%llu\n",
                 rounds, counts.scheduled.load(), counts.completed.load(),
                 (rounds + textureFrames) * capacity, counts.gpuNs.load());
}
}

static void runQueue(Connection &connection, Notifications &notifications, uint8_t *window,
                     uint8_t seed) {
    constexpr uint64_t base = RGFX_CONTEXT_ALLOCATIONS_OFFSET;
    constexpr uint64_t submit = base + JK_SUBMIT, complete = base + JK_COMPLETE;
    constexpr uint64_t input = base + JK_UPLOAD, output = base + JK_DOWNLOAD;
    constexpr uint32_t submitSize = 32768, completeSize = 16384;
    RgfxIdSpace ids;
    ids.setBases(2ULL << RGFX_CONTEXT_OBJ_ID_SHIFT, RGFX_CONTEXT_VA_BASE + 2 * RGFX_CONTEXT_VA_SPAN);
    RgfxRingWriter lifecycle(control, &connection, RGFX_CONTROL_RING_DATA_SIZE);
    RgfxRingWriter writer(window + JK_SUBMIT, submitSize, static_cast<uint32_t>(submit), ring,
                          &connection);
    RgfxSerializer serializer(lifecycle, ids);
    @autoreleasepool {
        RgfxCommandQueue *queue = [RgfxCommandQueue queueWithSubmitRing:&writer
                                                           submitOffset:submit
                                                         completeOffset:complete
                                                       completeDataSize:completeSize
                                                                    ids:&ids
                                                               maxCount:8
                                                                 device:nil
                                                             serializer:&serializer];
        require(queue != nil, "队列创建");
        [queue adoptReplyReader:new RgfxReplyReader(window + JK_COMPLETE, completeSize)];
        RgfxCompletionThread completions(Notifications::wait, &notifications);
        completions.add([queue sharedReplyReader]);
        require(completions.start(), "完成线程启动");
        auto buffer = [&](uint64_t offset) {
            return [RgfxBuffer bufferOverHostMemoryWithContents:window + (offset - base)
                                                   regionOffset:offset
                                                         length:capacity
                                                        options:MTLResourceStorageModeShared
                                                    deallocator:nil
                                                         device:nil
                                                     serializer:&serializer];
        };
        exercise(queue, buffer(input), buffer(output), serializer, static_cast<uint8_t>(seed), connection);
        const auto raised = connection.request(1);
        while (completions.running())
            usleep(100);
        require(raised == notifications.received.load() && raised > 0, "中断计数不一致");
        std::fprintf(stderr, "METAL_IRQ received=%llu\n", notifications.received.load());
        if (notifications.fd >= 0)
            close(notifications.fd);
    }
    require(serializer.postWaitingDestroys() && lifecycle.flushLater(), "资源释放");
    require(connection.request(UINT32_MAX) == rounds * 2 + textureFrames, "命令总数");
}

static bool runWindow(uint8_t *p, const char *mode, bool present = false) {
    jk::WindowTransport local(p);
    Notifications notifications{-1};
    notifications.local = &local;
    Connection connection;
    connection.local = &local;
    connection.present = present;
    runQueue(connection, notifications, p, local.start());
    std::fprintf(stderr, "METAL_WINDOW mode=%s bytes=%d\n", mode, JK_WINDOW_SIZE);
    return true;
}

int main(int argc, char **argv) {
    alarm(90);
    require(argc == 2, "命令行参数");
    const bool present = !std::strcmp(argv[1], "--iokit-present");
    if (!std::strcmp(argv[1], "--iokit-window") || present) {
        int rc = jk::mappedWindow([present](uint8_t *p) { return runWindow(p, "iokit", present); });
        if (rc == 0)
            std::fprintf(stderr, "RGFXPASS\n");
        return rc;
    }
    if (!std::strcmp(argv[1], "--ram-window")) {
        alignas(64) std::array<uint8_t, JK_WINDOW_SIZE> window{};
        runWindow(window.data(), "ram");
        std::fprintf(stderr, "RGFXPASS\n");
        return 0;
    }
    require(std::atoi(argv[1]) > 2, "中断管道");
    Notifications notifications{std::atoi(argv[1])};
    std::array<uint64_t, 8> layout{};
    transfer(layout.data(), sizeof(layout), false);
    const auto [length, submit, complete, submitSize, completeSize, input, output, seed] = layout;
    constexpr uint64_t base = RGFX_CONTEXT_ALLOCATIONS_OFFSET;
    struct stat st{};
    require(fstat(STDIN_FILENO, &st) == 0 && length == static_cast<uint64_t>(st.st_size) &&
                submit == base + JK_SUBMIT && complete == base + JK_COMPLETE && submitSize == 32768 &&
                completeSize == 16384 && input == base + JK_UPLOAD && output == base + JK_DOWNLOAD &&
                length == base + JK_WINDOW_SIZE && seed && seed <= 255,
            "共享区布局");
    auto *p = static_cast<uint8_t *>(
        mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, STDIN_FILENO, 0));
    require(p != MAP_FAILED, "共享区映射");
    Connection connection;
    runQueue(connection, notifications, p + base, static_cast<uint8_t>(seed));
    require(munmap(p, length) == 0, "共享区释放");
    std::fprintf(stderr, "RGFXPASS\n");
    return 0;
}
