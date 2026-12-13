#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import "RgfxBuffer.h"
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
    jk::WindowTransport *local = nullptr;
    uint64_t request(uint32_t length, const void *message = nullptr) {
        std::lock_guard<std::mutex> guard(lock);
        if (local)
            return local->requestLocal(length, message);
        transfer(&length, sizeof(length), true);
        if (!length)
            return 0;
        if (message)
            transfer(const_cast<void *>(message), length, true);
        uint64_t answer = 0;
        transfer(&answer, sizeof(answer), false);
        require(answer != 0, "设备拒绝请求");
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

void exercise(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst, uint8_t seed) {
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
    std::fprintf(stderr, "METAL_QUEUE rounds=%u scheduled=%u completed=%u checked=%zu gpu_ns=%llu\n",
                 rounds, counts.scheduled.load(), counts.completed.load(), rounds * capacity,
                 counts.gpuNs.load());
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
        exercise(queue, buffer(input), buffer(output), static_cast<uint8_t>(seed));
        const auto raised = connection.request(1);
        while (completions.running())
            usleep(100);
        require(raised == notifications.received.load() && raised > 0, "中断计数不一致");
        std::fprintf(stderr, "METAL_IRQ received=%llu\n", notifications.received.load());
        if (notifications.fd >= 0)
            close(notifications.fd);
    }
    require(serializer.postWaitingDestroys() && lifecycle.flushLater(), "资源释放");
    require(connection.request(UINT32_MAX) == rounds * 2, "命令总数");
}

static bool runWindow(uint8_t *p, const char *mode) {
    jk::WindowTransport local(p);
    Notifications notifications{-1};
    notifications.local = &local;
    Connection connection;
    connection.local = &local;
    runQueue(connection, notifications, p, local.start());
    std::fprintf(stderr, "METAL_WINDOW mode=%s bytes=%d\n", mode, JK_WINDOW_SIZE);
    return true;
}

int main(int argc, char **argv) {
    alarm(90);
    require(argc == 2, "命令行参数");
    if (!std::strcmp(argv[1], "--iokit-window")) {
        int rc = jk::mappedWindow([](uint8_t *p) { return runWindow(p, "iokit"); });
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
