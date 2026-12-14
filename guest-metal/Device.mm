#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/CAMetalLayer.h>
#import "JKMetalSession.h"
#include "RgfxCaps.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <os/log.h>
#import "RgfxBuffer.h"
#import "RgfxTexture.h"
#import "RgfxDepthStencilState.h"
#import "RgfxSampler.h"
#import "RgfxLibrary.h"
#import "RgfxLibraryFile.h"
#include "RgfxAirArguments.hpp"
#import "RgfxRenderPipelineState.h"
#import "RgfxCommandObjects.h"
#include "RgfxObjectModel.hpp"
#include "RgfxCompletionThread.hpp"
#include "RgfxReplyReader.hpp"
#include "RgfxRingWriter.hpp"
#include "RgfxSerializer.hpp"
#include "RgfxRegion.hpp"
#include "MappedWindow.h"
#include "Accelerator.h"
#include "MetalNode.h"
#include "Catalog.h"
#if JK_IOGPU_BASE
#import "RgfxArgumentEncoder.h"
#import "RgfxMetalPrivate.h"
#include "RgfxFeatureProfile.hpp"
#include <objc/runtime.h>
#endif
#include "WindowTransport.hpp"
#include "VMnet.hpp"
#include "ProviderLink.hpp"
#include "Profile.hpp"
#include <memory>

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

@class JKWindowDevice;

#if JK_IOGPU_BASE
@interface RgfxCommandQueue (JKQueueLimit)
- (void)jkSetUnclaimedLimit:(NSUInteger)count;
@end

static size_t readbackPitch(NSUInteger width) {
    return (width * 4 + 255) & ~size_t{255};
}

@interface JKSurfaceTexture : RgfxTexture
@property(nonatomic,strong) id<MTLBuffer> readback;
@property(nonatomic,strong) id<MTLBuffer> sourceCopy;
- (void)attachSurface:(IOSurfaceRef)surface;
- (BOOL)copyToSurface;
@end

@implementation JKSurfaceTexture {
    IOSurfaceRef _backing;
}
- (void)attachSurface:(IOSurfaceRef)surface {
    _backing = (IOSurfaceRef)CFRetain(surface);
}
- (IOSurfaceRef)iosurface { return _backing; }
- (NSUInteger)iosurfacePlane { return 0; }
- (BOOL)copyToSurface {
    const auto row = self.width * 4;
    const auto pitch = readbackPitch(self.width);
    const auto stride = IOSurfaceGetBytesPerRow(_backing);
    if (!_readback || !_readback.contents || pitch * self.height != _readback.length ||
        IOSurfaceLock(_backing, 0, nullptr) != kIOReturnSuccess)
        return NO;
    auto *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(_backing));
    auto *src = static_cast<const uint8_t *>(_readback.contents);
    if (dst)
        for (NSUInteger y = 0; y < self.height; ++y)
            std::memcpy(dst + y * stride, src + y * pitch, row);
    if (IOSurfaceUnlock(_backing, 0, nullptr) != kIOReturnSuccess || !dst)
        return NO;
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_CTX sha;
    CC_SHA256_Init(&sha);
    for (NSUInteger y = 0; y < self.height; ++y)
        CC_SHA256_Update(&sha, src + y * pitch, static_cast<CC_LONG>(row));
    CC_SHA256_Final(hash, &sha);
    std::fprintf(stderr, "LAYER_COPY surface=%u bytes=%zu sha256=", IOSurfaceGetID(_backing),
                 size_t(row * self.height));
    for (auto b : hash)
        std::fprintf(stderr, "%02x", b);
    std::fprintf(stderr, "\n");
    return YES;
}
- (void)dealloc {
    if (_backing) {
        std::fprintf(stderr, "%s surface=%u\n", !_sourceCopy ? "LAYER_RELEASE" :
                     self.usage == MTLTextureUsageRenderTarget ? "TARGET_RELEASE" : "INPUT_RELEASE",
                     IOSurfaceGetID(_backing));
        CFRelease(_backing);
        _backing = nullptr;
    }
}
@end

bool jkPresent(id<MTLCommandBuffer> command, id<MTLDrawable> drawable,
               void (^present)(id<MTLDrawable>)) {
    if (![drawable respondsToSelector:@selector(texture)])
        return false;
    id<MTLTexture> target = [(id<CAMetalDrawable>)drawable texture];
    if (![target isKindOfClass:JKSurfaceTexture.class])
        return false;
    auto *texture = (JKSurfaceTexture *)target;
    id<MTLBuffer> buffer = texture.readback;
    if (texture.device != command.device || !buffer)
        [NSException raise:NSInvalidArgumentException format:@"图层与命令缓冲不属于同一设备"];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
               sourceSize:MTLSizeMake(texture.width,texture.height,1)
                 toBuffer:buffer destinationOffset:0 destinationBytesPerRow:readbackPitch(texture.width)
    destinationBytesPerImage:buffer.length];
    [blit endEncoding];
    // 虚拟 GPU 必须先完成回读，显示服务器才能使用这张 IOSurface。
    [command addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.status == MTLCommandBufferStatusCompleted && !done.error && [texture copyToSurface])
            present(drawable);
        else
            std::fprintf(stderr, "LAYER_PRESENT_FAILED\n");
    }];
    return true;
}
#endif

namespace {
constexpr size_t capacity = 65536;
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
    jk::WindowResources owned;
    jk::WindowResources &resources() { return local ? local->resources : owned; }
    RgfxPipelineReflection reflection{};
    uint64_t request(uint32_t length, const void *message = nullptr, uint32_t *status = nullptr) {
        std::lock_guard<std::mutex> guard(lock);
        if (status)
            *status = RGFX_STATUS_OK;
        RgfxMsgHeader header{};
        if (message && length >= sizeof(header))
            std::memcpy(&header, message, sizeof(header));
        auto *reply = header.type == RGFX_CMD_RENDER_PIPELINE_CREATE ? &reflection : nullptr;
        if (local)
            return local->requestLocal(length, message, reply, status);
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
        require(owned.track(header.type, message, length), "设备进程资源登记");
        return answer;
    }
};

bool control(void *ctx, const void *message, uint32_t n, uint64_t *seq, uint32_t *status) {
    const auto value = static_cast<Connection *>(ctx)->request(n, message, status);
    if (seq)
        *seq = value;
    return value != 0;
}

void ring(void *ctx, uint32_t) { static_cast<Connection *>(ctx)->request(0); }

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


using jk::Profile;

// Reims 从 region 的分配起点之后读取布局。前段只预留虚拟地址，不映射设备内存。
class LayoutRegion {
    static constexpr uint64_t size = 65536;
    static constexpr uint64_t slots = 4;
    static constexpr uint64_t floor = RGFX_ALLOCATIONS_OFFSET;
    static constexpr uint64_t length = floor + slots * size;
    uint8_t *memory = nullptr;
    std::unique_ptr<RgfxRegion> region;
    std::mutex lock;
    std::array<uint64_t,slots> active{};
    jk::WindowTransport *transport = nullptr;

    static bool allocate(void *ctx, uint64_t bytes, uint64_t align, uint64_t *offset) {
        auto &self = *static_cast<LayoutRegion *>(ctx);
        std::lock_guard<std::mutex> guard(self.lock);
        if (!bytes || bytes > size || !align || size % align)
            return false;
        for (size_t i = 0; i < slots; ++i) {
            if (self.active[i])
                continue;
            self.active[i] = bytes;
            *offset = floor + i * size;
            return true;
        }
        return false;
    }
    static void release(void *ctx, uint64_t offset) {
        auto &self = *static_cast<LayoutRegion *>(ctx);
        std::lock_guard<std::mutex> guard(self.lock);
        require(offset >= floor && offset < length && (offset-floor)%size == 0, "参数布局块编号错误");
        self.active[(offset-floor)/size] = 0;
    }
    static bool ask(void *ctx, const void *data, uint32_t n, void *answer, uint32_t capacity,
                    uint32_t *received) {
        auto &self = *static_cast<LayoutRegion *>(ctx);
        if (data && n == sizeof(RgfxSamplerCreate) + sizeof(RgfxSamplerCreateExt) &&
            answer && capacity >= sizeof(RgfxSamplerState) && received) {
            RgfxSamplerCreate desc{};
            std::memcpy(&desc, data, sizeof(desc));
            if (desc.header.type == RGFX_CMD_SAMPLER_CREATE && desc.header.size == n)
                return self.transport->sampler(desc.obj_id, data, n, answer, received);
        }
        RgfxArgumentLayoutQuery q{};
        if (n < sizeof(q) || n > 4096 || !answer || capacity < sizeof(RgfxComplete) || !received)
            return false;
        std::memcpy(&q, data, sizeof(q));
        if (q.header.type != RGFX_CMD_ARGUMENT_LAYOUT || q.header.size != n ||
            q.source != RGFX_ARGUMENT_SOURCE_FUNCTION || q.constant_count || q.buffer_index >= 8 ||
            q.reply_offset < floor || q.reply_offset >= length || (q.reply_offset-floor)%size ||
            !q.reply_length || q.reply_length > size)
            return false;
        {
            std::lock_guard<std::mutex> guard(self.lock);
            if (q.reply_length != self.active[(q.reply_offset-floor)/size])
                return false;
        }
        return self.transport->argumentLayout(data,n,self.memory+q.reply_offset,q.reply_length,
                                              answer,received);
    }
public:
    ~LayoutRegion() {
        region.reset();
        if (memory)
            munmap(memory,length);
    }
    void bind(jk::WindowTransport *link, RgfxSerializer &serializer) {
        transport = link;
        serializer.setAsker(ask,this);
    }
    RgfxRegion *get() {
        if (region)
            return region.get();
        void *base = mmap(nullptr,length,PROT_READ|PROT_WRITE,MAP_ANON|MAP_PRIVATE,-1,0);
        if (base == MAP_FAILED)
            return nullptr;
        memory = static_cast<uint8_t *>(base);
        region = std::make_unique<RgfxRegion>(memory,length);
        region->setBlockSource(allocate,release,this);
        return region.get();
    }
};

struct Context {
    static constexpr uint64_t base = RGFX_CONTEXT_ALLOCATIONS_OFFSET;
    Connection &connection;
    Notifications &notifications;
    uint8_t *window;
    RgfxCaps caps;
    RgfxIdSpace ids;
    RgfxRingWriter lifecycle;
    RgfxRingWriter writer;
    LayoutRegion layouts;
    RgfxSerializer serializer;
    RgfxCompletionThread completions;

    Context(Connection &c, Notifications &n, uint8_t *p, const Profile &profile)
        : connection(c), notifications(n), window(p),
          lifecycle(control, &c, c.local ? jk::WindowTransport::libraryLimit : RGFX_CONTROL_RING_DATA_SIZE),
          writer(p + JK_SUBMIT, 32768, static_cast<uint32_t>(base + JK_SUBMIT), ring, &c),
          serializer(lifecycle, ids), completions(Notifications::wait, &n) {
        const auto &info = profile.info;
        if (c.local)
            layouts.bind(c.local, serializer);
        require(profile.valid() && caps.load(info), "宿主设备能力不匹配");
        ids.setBases(2ULL << RGFX_CONTEXT_OBJ_ID_SHIFT, RGFX_CONTEXT_VA_BASE + 2 * RGFX_CONTEXT_VA_SPAN);
        std::fprintf(stderr, "METAL_CAPS version=%u info=%u name_bytes=%u formats=%u families=%u features=%llu\n",
                     profile.version, info.version, info.name_len, info.format_count, info.family_count, profile.features);
        uint8_t hash[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(&profile, sizeof(profile), hash);
        std::fprintf(stderr, "METAL_PROFILE sha256=");
        for (auto b : hash)
            std::fprintf(stderr, "%02x", b);
        std::fprintf(stderr, "\n");
    }

    void drain() {
        const auto raised = connection.request(1);
        while (completions.running())
            usleep(100);
        require(raised == notifications.received.load(), "中断计数不一致");
        std::fprintf(stderr, "METAL_IRQ received=%llu\n", notifications.received.load());
        if (notifications.fd >= 0)
            close(notifications.fd);
    }
};

struct PrivateRings {
    uint8_t *bytes = nullptr;
    PrivateRings() {
        void *data = mmap(nullptr, jk::WindowResources::privateBytes, PROT_READ | PROT_WRITE,
                          MAP_ANON | MAP_PRIVATE, -1, 0);
        if (data != MAP_FAILED)
            bytes = static_cast<uint8_t *>(data);
    }
    ~PrivateRings() {
        if (bytes)
            munmap(bytes, jk::WindowResources::privateBytes);
    }
    PrivateRings(const PrivateRings &) = delete;
    PrivateRings &operator=(const PrivateRings &) = delete;
};

struct Discovery {
    io_service_t port = IO_OBJECT_NULL;
    uint64_t endpoint = 0;
    bool pooled = false;
    bool bulk = false;
    Profile profile{};
    RgfxCaps caps;

    ~Discovery() {
        if (port)
            IOObjectRelease(port);
    }

    bool inspect(io_service_t service, uint64_t entry) {
        jk::ProviderLink local;
        if (!local.inspect(entry, &profile, sizeof(profile), pooled) || !profile.valid() ||
            !caps.load(profile.info) || IOObjectRetain(service) != KERN_SUCCESS)
            return false;
        port = service;
        endpoint = entry;
        return true;
    }
};

struct RemoteSession {
    jk::VMnet network;
    jk::ProviderLink provider;
    std::unique_ptr<jk::WindowTransport> transport;
    Notifications notifications{-1};
    Connection connection;
    std::unique_ptr<Context> context;
    uint8_t seed = 0;

    bool start(uint8_t *window, const char *address, const char *host, uint64_t entry,
               const Discovery *discovery) {
        const bool local = !address && !host;
        const int socket = local ? provider.open(entry) : network.acceptHost(address, host);
        if (socket < 0)
            return false;
        const bool compare = [NSBundle.mainBundle.bundleIdentifier isEqualToString:@"local.jk.PortTest"] &&
                             [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestCompareReads"] boolValue];
        transport = std::make_unique<jk::WindowTransport>(window, socket, socket, true,
                                                         discovery && discovery->pooled, compare);
        connection.local = notifications.local = transport.get();
        Profile profile{};
        seed = transport->start(&profile, sizeof(profile), discovery && discovery->pooled);
        if (!seed || !profile.valid() || (local && !provider.ready(15000)))
            return false;
        if (discovery && std::memcmp(&profile, &discovery->profile, sizeof(profile))) {
            transport->requestLocal(1, nullptr, nullptr);
            transport->requestLocal(UINT32_MAX, nullptr, nullptr);
            return false;
        }
        if (local)
            std::fprintf(stderr, "METAL_PROVIDER entry=%llu\n", entry);
        context = std::make_unique<Context>(connection, notifications, window, profile);
        return true;
    }
};

// PCI 模式下显示器和加速器共用物理父节点，图形队列仍连接原来的项目服务。
static bool routeForPort(io_service_t port, bool published, uint64_t &parentID, uint64_t &endpoint) {
    io_registry_entry_t parent = IO_OBJECT_NULL;
    if (IORegistryEntryGetParentEntry(port, kIOServicePlane, &parent) != KERN_SUCCESS)
        return false;
    const bool direct = IOObjectConformsTo(parent, published ? JK_METAL_SERVICE : JK_SERVICE);
    const bool pci = published && IOObjectConformsTo(parent, "IOPCIDevice");
    const bool valid = IORegistryEntryGetRegistryEntryID(parent, &parentID) == KERN_SUCCESS;
    IOObjectRelease(parent);
    if (!valid || !parentID || (!direct && !pci))
        return false;
    if (direct) {
        endpoint = parentID;
        return true;
    }
    CFTypeRef property = IORegistryEntryCreateCFProperty(port, CFSTR(JK_METAL_BACKEND), kCFAllocatorDefault, 0);
    if (!property)
        return false;
    int64_t expected = 0;
    const bool numbered = CFGetTypeID(property) == CFNumberGetTypeID() &&
        CFNumberGetValue(static_cast<CFNumberRef>(property), kCFNumberSInt64Type, &expected);
    CFRelease(property);
    if (!numbered || expected <= 0)
        return false;
    auto backend = IORegistryEntryFromPath(kIOMainPortDefault, "IOService:/IOResources/" JK_SERVICE "/" JK_METAL_SERVICE);
    if (!backend)
        return false;
    const bool found = IOObjectConformsTo(backend, JK_METAL_SERVICE) &&
        IORegistryEntryGetRegistryEntryID(backend, &endpoint) == KERN_SUCCESS &&
        endpoint == static_cast<uint64_t>(expected) && endpoint != parentID;
    IOObjectRelease(backend);
    return found;
}

static int runSession(const char *mode, JKMetalWork work);
static JKWindowDevice *openMapped(bool accelerator, int &status);
}

#if JK_IOGPU_BASE
@interface JKWindowDevice : IOGPUMetalDevice <MTLDevice, MTLDeviceSPI, JKMetalSession, JKRemoteDevice, RgfxRegionHolder>
#else
@interface JKWindowDevice : NSObject <MTLDevice, JKMetalSession, JKRemoteDevice>
#endif
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (instancetype)initMappedAccelerator:(mach_port_t)port;
- (instancetype)initAccelerator:(mach_port_t)port deferred:(BOOL)deferred;
- (BOOL)connectAddress:(const char *)address host:(const char *)host;
- (instancetype)initWithBridgePort:(mach_port_t)port;
- (uint8_t *)window;
- (BOOL)closeWindow;
- (BOOL)bindContext:(Context *)ctx;
- (id<MTLCommandQueue>)jkPrepareQueue;
- (BOOL)jkPrepareResource:(const char *)kind;
- (void)finish;
@end

@implementation JKWindowDevice {
    jk::WindowMapping _mapping;
    std::unique_ptr<PrivateRings> _rings;
    std::unique_ptr<RemoteSession> _remote;
    std::unique_ptr<Discovery> _discovery;
    const RgfxCaps *_caps;
    Context *_ctx;
    RgfxCommandQueue *_queue;
    RgfxCommandQueue *_secondQueue;
    bool _queueClaimed;
    bool _atExit;
    bool _runtime;
    NSUInteger _libraryBytes;
    bool _pipeline;
    NSString *_name;
    uint64_t _entryID;
}

+ (int)runMode:(const char *)mode work:(JKMetalWork)work {
    return runSession(mode, work);
}

+ (id<JKRemoteDevice>)newDeviceAtAddress:(const char *)address host:(const char *)host
                            accelerator:(BOOL)accelerator {
    int status = 0;
    JKWindowDevice *device = openMapped(accelerator, status);
    if (!device)
        return nil;
    if (![device connectAddress:address host:host])
        return nil;
    return device;
}

- (BOOL)connectAddress:(const char *)address host:(const char *)host {
    auto *window = _rings ? _rings->bytes : _mapping.data();
    if (_remote || !window)
        return NO;
    auto session = std::make_unique<RemoteSession>();
    if (!session->start(window, address, host, _discovery ? _discovery->endpoint : _entryID,
                        _discovery.get()) ||
        ![self bindContext:session->context.get()])
        return NO;
    _remote = std::move(session);
#if JK_IOGPU_BASE
    // 设备可能由框架持有至进程退出。只弱引用它，先释放的设备仍走 dealloc。
    __weak JKWindowDevice *weakDevice = self;
    const int registered = atexit_b(^{
        @autoreleasepool {
            JKWindowDevice *device = weakDevice;
            if (device && device->_remote) {
                device->_atExit = true;
                const uint64_t count = [device endSession];
                if (count != UINT64_MAX)
                    std::fprintf(stderr, "METAL_EXIT_CLOSE commands=%llu\n", count);
            }
        }
    });
    if (registered != 0) {
        [self endSession];
        return NO;
    }
#endif
    std::fprintf(stderr, "METAL_WINDOW mode=%s bytes=%d\n",
                 _rings ? "pooled" : (_entryID ? "accelerator" : "iokit"), JK_WINDOW_SIZE);
    return YES;
}

- (void)dealloc {
    if (_remote && !_atExit) {
        const uint64_t completed = [self endSession];
        if (completed != UINT64_MAX)
            std::fprintf(stderr, "METAL_AUTOCLOSE commands=%llu\n", completed);
    }
}

- (uint8_t)sessionSeed { return _remote ? _remote->seed : 0; }

- (uint64_t)endSession {
    if (!_remote)
        return 0;
    auto &ctx = *_remote->context;
    if (_queue) {
        @autoreleasepool {
            [self finish];
        }
    } else {
        ctx.connection.request(1);
        _ctx = nullptr;
        _caps = _discovery ? &_discovery->caps : nullptr;
    }
    if (_remote->transport->deviceLost())
        ctx.serializer.stopWaitingWrites();
    require(ctx.serializer.postWaitingDestroys() && ctx.lifecycle.flushLater(), "远程设备资源释放");
    const bool retained = _atExit && _remote->transport->retireAtExit();
    const auto count = ctx.connection.request(UINT32_MAX);
    if (retained)
        return count;
    _remote.reset();
    if (_rings) {
        _rings.reset();
        std::fprintf(stderr, "METAL_PRIVATE_CLOSE bytes=%d\n", JK_WINDOW_SIZE);
    } else {
        require([self closeWindow], "释放远程设备映射");
        std::fprintf(stderr, "IOKit ABI=%d bytes=%d\n", JK_ABI, JK_WINDOW_SIZE);
    }
    return count;
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port {
    NSBundle *bundle = [NSBundle bundleForClass:JKWindowDevice.class];
    NSString *path = [bundle pathForResource:@"JKEndpoint" ofType:@"plist"];
#if JK_IOGPU_BASE
    if (!path)
        return [self initAccelerator:port deferred:YES];
#endif
    self = [self initMappedAccelerator:port];
    if (!self)
        return nil;
    if (!path) {
        _mapping.close();
        return nil;
    }
    NSDictionary *config = [NSDictionary dictionaryWithContentsOfFile:path];
    NSString *address = config[@"GuestAddress"];
    NSString *host = config[@"HostAddress"];
    NSNumber *entry = config[@"RegistryID"];
    if (![entry isKindOfClass:NSNumber.class] || entry.unsignedLongLongValue != _entryID ||
        ![address isKindOfClass:NSString.class] || ![host isKindOfClass:NSString.class] ||
        ![self connectAddress:address.UTF8String host:host.UTF8String]) {
        _mapping.close();
        return nil;
    }
    return self;
}

- (instancetype)initMappedAccelerator:(mach_port_t)port {
    return [self initAccelerator:port deferred:NO];
}

- (instancetype)initAccelerator:(mach_port_t)port deferred:(BOOL)deferred {
    if (!port || !IOObjectConformsTo(port, "IOAccelerator"))
        return nil;
    const bool published = IOObjectConformsTo(port, JK_PUBLISHED);
#if JK_IOGPU_BASE
    if (published ? !deferred :
        (!IOObjectConformsTo(port, JK_METAL_SERVICE) && !IOObjectConformsTo(port, JK_ACCELERATOR)))
        return nil;
#else
    if (!IOObjectConformsTo(port, JK_ACCELERATOR))
        return nil;
#endif
    uint64_t parentID = 0, entryID = 0, endpoint = 0;
    const bool valid = routeForPort(port, published, parentID, endpoint) &&
                       IORegistryEntryGetRegistryEntryID(port, &entryID) == KERN_SUCCESS;
    if (!valid || !parentID || !entryID || entryID == parentID)
        return nil;
#if JK_IOGPU_BASE
    self = [super initWithAcceleratorPort:port];
    std::fprintf(stderr, "METAL_IOGPU entry=%llu initialized=%d\n", entryID, self != nil);
#else
    self = [super init];
#endif
    if (!self)
        return nil;
    _entryID = entryID;
    if (deferred) {
        if (!published && !IOObjectConformsTo(port, JK_METAL_SERVICE))
            return nil;
        _discovery = std::make_unique<Discovery>();
        if (!_discovery->inspect(port, published ? endpoint : entryID) ||
            (published && !_discovery->pooled))
            return nil;
        _discovery->bulk = published && jk::ProviderLink().supportsBulk(endpoint);
        _caps = &_discovery->caps;
        _name = [NSString stringWithUTF8String:_caps->name()];
        if (!_name.length)
            return nil;
        std::fprintf(stderr, "METAL_DISCOVER entry=%llu parent=%llu mapped=0\n", entryID, parentID);
        return self;
    }
    if (!_mapping.open(port, JK_ACCEL_CONNECTION))
        return nil;
    std::fprintf(stderr, "METAL_ACCELERATOR entry=%llu parent=%llu type=%u\n", entryID, parentID,
                 JK_ACCEL_CONNECTION);
    return self;
}

- (instancetype)initWithBridgePort:(mach_port_t)port {
    self = [super init];
    if (!self || !port || !IOObjectConformsTo(port, JK_SERVICE) || !_mapping.open(port, JK_CONNECTION))
        return nil;
    return self;
}

- (uint8_t *)window { return _mapping.data(); }
- (BOOL)closeWindow { return _mapping.close(); }

- (BOOL)bindContext:(Context *)ctx {
    if (_ctx || !ctx || (_mapping.data() && ctx->window != _mapping.data()))
        return NO;
    _ctx = ctx;
    if (!_discovery) {
        _caps = &ctx->caps;
        _name = [NSString stringWithUTF8String:ctx->caps.name()];
    }
    return _name.length != 0;
}

- (NSString *)name { return _name; }
#if JK_IOGPU_BASE
- (NSUInteger)featureProfile {
    static const auto value = rgfx_profile::forGuest(objc_getClass("MTLArchitecture") != Nil);
    std::fprintf(stderr, "METAL_FEATURE_PROFILE value=%llu\n", static_cast<unsigned long long>(value));
    return value;
}

- (void)doesNotRecognizeSelector:(SEL)selector {
    std::fprintf(stderr, "METAL_MISSING %s\n", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}

// 基类在设备能力页可用前也可能查询限制。此时沿用上游为 x86 设备选用的初始化值。
- (NSUInteger)maxVertexSamplers { return _caps ? _caps->limit(kRgfxLimitMaxVertexSamplers) : 16; }
- (NSUInteger)maxFragmentTextures { return _caps ? _caps->limit(kRgfxLimitMaxFragmentTextures) : 128; }
- (NSUInteger)maxComputeTextures { return _caps ? _caps->limit(kRgfxLimitMaxComputeTextures) : 128; }
- (NSUInteger)maxComputeThreadgroupMemory {
    return _caps ? _caps->limit(kRgfxLimitMaxComputeThreadgroupMemory) : 32768;
}
- (NSUInteger)maxVertexAmplificationCount {
    return _caps ? _caps->maxVertexAmplificationCount() : 1;
}
- (BOOL)supportsPrimitiveType:(NSUInteger)type {
    return type == MTLPrimitiveTypeTriangle && _caps && _caps->supportsPrimitiveType(type);
}
- (NSUInteger)linearTextureAlignmentBytes {
    return _caps ? _caps->limit(kRgfxLimitLinearTextureAlignmentBytes) : 0;
}
- (NSUInteger)deviceLinearTextureAlignmentBytes {
    return _caps ? _caps->limit(kRgfxLimitDeviceLinearTextureAlignmentBytes) : 0;
}
- (BOOL)isFramebufferReadSupported { return NO; }
- (BOOL)supportsTileShaders { return NO; }
- (BOOL)supportsNonSquareTileShaders { return NO; }
- (BOOL)supportsImageBlocks { return NO; }
- (id<MTLTexture>)newTextureWithSurface:(NSUInteger)surfaceId buffer:(NSUInteger)buffer {
    return nil;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                                               error:(NSError **)error {
    if (error)
        *error = [NSError errorWithDomain:@"local.jk.JKIOGPU.Compute" code:1
                                 userInfo:@{NSLocalizedDescriptionKey: @"当前后端未接入计算管线"}];
    return nil;
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    NSError *error = nil;
    [self newComputePipelineStateWithDescriptor:desc error:&error];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ handler(nil, error); });
}
#endif
- (uint64_t)registryID { return _entryID ? _entryID : (_caps ? _caps->registryId() : 0); }
- (BOOL)isLowPower { return _caps && _caps->identityFlag(kRgfxIdentityIsLowPower); }
- (BOOL)isHeadless { return _caps && _caps->identityFlag(kRgfxIdentityIsHeadless); }
- (BOOL)hasUnifiedMemory { return _caps && _caps->identityFlag(kRgfxIdentityHasUnifiedMemory); }
- (NSUInteger)maxBufferLength {
    if (!_caps)
        return 0;
    return _discovery && _discovery->bulk ? jk::WindowResources::bulkBytes : capacity;
}
- (BOOL)supportsTextureSampleCount:(NSUInteger)n {
    return _caps && n == 1 && _caps->supportsSampleCount(1);
}
- (BOOL)supportsFamily:(MTLGPUFamily)family {
    return _caps && _caps->supportsFamily(family);
}
- (MTLSize)maxThreadsPerThreadgroup {
    if (!_caps)
        return MTLSizeMake(0, 0, 0);
    const auto &caps = *_caps;
    return MTLSizeMake(caps.maxThreadsPerThreadgroup(0), caps.maxThreadsPerThreadgroup(1),
                       caps.maxThreadsPerThreadgroup(2));
}

- (id<MTLCommandQueue>)newCommandQueue {
    return [self newCommandQueueWithMaxCommandBufferCount:8];
}

#if JK_IOGPU_BASE
- (RgfxRegion *)region {
    @synchronized(self) {
        if (!_ctx || !_rings || !_discovery || !_runtime || !_ctx->connection.local ||
            _ctx->connection.local->deviceLost() ||
            !jk::ProviderLink().supportsArguments(_discovery->endpoint))
            return nullptr;
        return _ctx->layouts.get();
    }
}
#endif

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    @synchronized(self) {
        if (!count || count > 64 || _secondQueue || (_remote && _remote->transport->deviceLost()))
            return nil;
        if (_queueClaimed || count != 8) {
#if JK_IOGPU_BASE
            if (!_discovery || !_discovery->pooled ||
                !jk::ProviderLink().supportsDual(_discovery->endpoint))
                return nil;
            if (_queueClaimed) {
                _secondQueue = [self makeQueue:count];
                if (_secondQueue)
                    _secondQueue.replyReader = _queue.replyReader;
                return _secondQueue;
            }
#else
            return nil;
#endif
        }
        const bool prepared = _queue != nil;
        if (![self jkPrepareQueue])
            return nil;
#if JK_IOGPU_BASE
        if (count != 8)
            [_queue jkSetUnclaimedLimit:count];
#endif
        _queueClaimed = true;
        if (prepared)
            std::fprintf(stderr, "METAL_QUEUE_CLAIM entry=%llu\n", _entryID);
        return _queue;
    }
}

// Reims 传输先分配队列编号。系统 API 可以先创建资源，第一次显式取队列时交付同一对象。
- (BOOL)jkPrepareResource:(const char *)kind {
    @synchronized(self) {
        if (_remote && _remote->transport->deviceLost())
            return NO;
        if (_queue)
            return YES;
        if (!_discovery || !_discovery->pooled || ![self jkPrepareQueue])
            return NO;
        std::fprintf(stderr, "METAL_RESOURCE_FIRST kind=%s entry=%llu\n", kind, _entryID);
        return YES;
    }
}

- (id<MTLCommandQueue>)jkPrepareQueue {
    @synchronized(self) {
        if (_queue)
            return _queue;
        if (_discovery && !_ctx) {
            uint64_t parentID = 0, endpoint = 0;
            const bool published = _entryID != _discovery->endpoint;
            const bool valid = routeForPort(_discovery->port, published, parentID, endpoint) &&
                (!published || endpoint == _discovery->endpoint);
            if (!valid)
                return nil;
            if (parentID != endpoint)
                std::fprintf(stderr, "METAL_PCI entry=%llu pci=%llu endpoint=%llu\n", _entryID, parentID, endpoint);
            if (_discovery->pooled)
                _rings = std::make_unique<PrivateRings>();
            else if (!_mapping.open(_discovery->port, JK_ACCEL_CONNECTION))
                return nil;
            if (![self connectAddress:nullptr host:nullptr]) {
                _rings.reset();
                _mapping.close();
                return nil;
            }
            if (_rings)
                std::fprintf(stderr, "METAL_POOLED entry=%llu parent=%llu\n", _entryID, parentID);
            else
                std::fprintf(stderr, "METAL_ACCELERATOR entry=%llu parent=%llu type=%u\n",
                             _entryID, parentID, JK_ACCEL_CONNECTION);
        }
        return [self buildQueue:8];
    }
}

- (RgfxCommandQueue *)makeQueue:(NSUInteger)count {
    if (!_ctx)
        return nil;
    return [RgfxCommandQueue queueWithSubmitRing:&_ctx->writer
                                     submitOffset:Context::base + JK_SUBMIT
                                   completeOffset:Context::base + JK_COMPLETE
                                 completeDataSize:16384
                                              ids:&_ctx->ids
                                         maxCount:count
                                           device:self
                                       serializer:&_ctx->serializer];
}

- (id<MTLCommandQueue>)buildQueue:(NSUInteger)count {
    _queue = [self makeQueue:count];
    if (!_queue)
        return nil;
    [_queue adoptReplyReader:new RgfxReplyReader(_ctx->window + JK_COMPLETE, 16384)];
    _ctx->completions.add([_queue sharedReplyReader]);
    require(_ctx->completions.start(), "完成线程启动");
    return _queue;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    if (!length || length > self.maxBufferLength ||
        (options != MTLResourceStorageModeShared && options != MTLResourceStorageModeManaged) ||
        ![self jkPrepareResource:"buffer"]) {
        os_log_error(OS_LOG_DEFAULT,"JKGPU_BUFFER_DECLINED bytes=%{public}lu options=%{public}lu",
                     (unsigned long)length, (unsigned long)options);
        return nil;
    }
    const bool managed = options == MTLResourceStorageModeManaged && _rings && _discovery &&
                         (_runtime || jk::ProviderLink().supportsDraw(_discovery->endpoint));
    if (options != MTLResourceStorageModeShared && !managed)
        return nil;
    @synchronized(self) {
        const uint64_t offset = _ctx->connection.resources().fit(length);
        if (!offset) {
            os_log_error(OS_LOG_DEFAULT,"JKGPU_BUFFER_FULL bytes=%{public}lu",(unsigned long)length);
            return nil;
        }
        std::memset(_ctx->window + offset, 0, length);
        return [RgfxBuffer bufferOverHostMemoryWithContents:_ctx->window + offset
                                                  regionOffset:Context::base + offset
                                                        length:length
                                                       options:options
                                                   deallocator:nil
                                                        device:self
                                                    serializer:&_ctx->serializer];
    }
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length
                             options:(MTLResourceOptions)options {
    if (!bytes)
        return nil;
    auto buffer = [self newBufferWithLength:length options:options];
    if (buffer) {
        std::memcpy(buffer.contents, bytes, length);
        if (options == MTLResourceStorageModeManaged)
            [buffer didModifyRange:NSMakeRange(0, length)];
    }
    return buffer;
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    if (!desc || !_discovery || !_discovery->pooled ||
        !jk::ProviderLink().supportsLibraries(_discovery->endpoint) || ![self jkPrepareResource:"sampler"])
        return nil;
    @synchronized(self) {
        return [RgfxSampler samplerWithDescriptor:desc device:self serializer:&_ctx->serializer];
    }
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    // Tahoe 的默认描述也带有两个模板面。只接受从不改变结果或模板值的设置。
    const auto inert = [](MTLStencilDescriptor *face) {
        return !face || (face.stencilCompareFunction == MTLCompareFunctionAlways &&
                         face.stencilFailureOperation == MTLStencilOperationKeep &&
                         face.depthFailureOperation == MTLStencilOperationKeep &&
                         face.depthStencilPassOperation == MTLStencilOperationKeep);
    };
    if (!desc || desc.depthCompareFunction > MTLCompareFunctionAlways ||
        !inert(desc.frontFaceStencil) || !inert(desc.backFaceStencil) || !_discovery || !_discovery->pooled ||
        !jk::ProviderLink().supportsDepth(_discovery->endpoint) ||
        ![self jkPrepareResource:"depth-state"])
        return nil;
    @synchronized(self) {
        return [RgfxDepthStencilState depthStencilStateWithDescriptor:desc
                                                               device:self
                                                           serializer:&_ctx->serializer];
    }
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    const bool depth = desc.pixelFormat == MTLPixelFormatDepth16Unorm ||
                       desc.pixelFormat == MTLPixelFormatDepth32Float;
    const NSUInteger limit = depth ? 4096 : 128;
    if (!desc.width || desc.width > limit || !desc.height || desc.height > limit ||
        desc.depth != 1 || desc.arrayLength != 1 || desc.mipmapLevelCount != 1 ||
        desc.textureType != MTLTextureType2D || desc.sampleCount != 1 ||
        desc.resourceOptions != MTLResourceStorageModePrivate)
        return nil;
    const auto combined = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    if (depth) {
        if (!_discovery || !_discovery->pooled ||
            (desc.usage != MTLTextureUsageRenderTarget && desc.usage != combined) ||
            desc.width * desc.height * (desc.pixelFormat == MTLPixelFormatDepth16Unorm ? 2 : 4)
                > jk::WindowResources::surfaceBytes ||
            !jk::ProviderLink().supportsDepth(_discovery->endpoint))
            return nil;
    } else if (desc.pixelFormat != MTLPixelFormatBGRA8Unorm || desc.usage != combined) {
        return nil;
    }
    if (![self jkPrepareResource:"texture"])
        return nil;
    @synchronized(self) {
        if (!_ctx->connection.resources().canCreateTexture(depth))
            return nil;
        return [RgfxTexture textureWithDescriptor:desc heap:0 heapOffset:0
                                             device:self serializer:&_ctx->serializer];
    }
}

#if JK_IOGPU_BASE
- (id<MTLBuffer>)newLayerReadback:(NSUInteger)length {
    if (length <= capacity)
        return [self newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!_rings || !_ctx || _ctx->window != _rings->bytes)
        return nil;
    const auto offset = _ctx->connection.resources().surfaceOffset(length);
    if (!offset)
        return nil;
    std::memset(_rings->bytes + offset, 0, length);
    return [RgfxBuffer bufferOverHostMemoryWithContents:_rings->bytes + offset
                                          regionOffset:Context::base + offset length:length
                                               options:MTLResourceStorageModeShared
                                           deallocator:nil device:self serializer:&_ctx->serializer];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane {
    if (!surface || !desc || plane || ![self jkPrepareResource:"surface"])
        return nil;
    const bool drawable = [desc respondsToSelector:@selector(isDrawable)] &&
                          [(id<RgfxMetalTextureDescriptor>)desc isDrawable];
    const bool target = !drawable && desc.usage == MTLTextureUsageRenderTarget;
    if (!drawable) {
        if ((!target && desc.usage != MTLTextureUsageShaderRead) || !_rings || !_discovery ||
            (desc.storageMode != MTLStorageModeShared && desc.storageMode != MTLStorageModeManaged))
            return nil;
        jk::ProviderLink link;
        if (!(target ? link.supportsTarget(_discovery->endpoint) : link.supportsInput(_discovery->endpoint)))
            return nil;
    }
    const size_t w = desc.width, h = desc.height;
    const size_t stride = IOSurfaceGetBytesPerRow(surface);
    const bool srgb = desc.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB;
    std::fprintf(stderr, "%s id=%u width=%zu height=%zu format=%zu stride=%zu plane=%zu "
                 "tex_usage=%zu options=%zu mode=%zu type=%zu fourcc=%u bpe=%zu planes=%zu bytes=%zu\n",
                 drawable ? "LAYER_SURFACE" : target ? "TARGET_SURFACE" : "INPUT_SURFACE", IOSurfaceGetID(surface),
                 w,h,size_t(desc.pixelFormat),stride,size_t(plane),
                 size_t(desc.usage),size_t(desc.resourceOptions),size_t(desc.storageMode),
                 size_t(desc.textureType),IOSurfaceGetPixelFormat(surface),IOSurfaceGetBytesPerElement(surface),
                 IOSurfaceGetPlaneCount(surface),IOSurfaceGetAllocSize(surface));
    if (!_ctx || !_ctx->connection.local || plane || !w || w > 4096 || !h || h > 4096 ||
        readbackPitch(w) * h > jk::WindowResources::surfaceBytes ||
        IOSurfaceGetWidth(surface) != w || IOSurfaceGetHeight(surface) != h ||
        IOSurfaceGetPlaneCount(surface) || IOSurfaceGetBytesPerElement(surface) != 4 ||
        IOSurfaceGetPixelFormat(surface) != 0x42475241 || stride < 4*w ||
        stride > IOSurfaceGetAllocSize(surface) / h ||
        (!srgb && desc.pixelFormat != MTLPixelFormatBGRA8Unorm) || desc.textureType != MTLTextureType2D ||
        desc.sampleCount != 1 || desc.mipmapLevelCount != 1 || desc.depth != 1 || desc.arrayLength != 1)
        return nil;
    if ((srgb || w > 128 || h > 128) &&
        (!_rings || !_discovery || !jk::ProviderLink().supportsWide(_discovery->endpoint)))
        return nil;
    @synchronized(self) {
        auto *transport = _ctx->connection.local;
        if (drawable ? !transport->resources.canCreateTexture() : !transport->canImport())
            return nil;
        auto *host = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:desc.pixelFormat
                                                                       width:w height:h mipmapped:NO];
        host.storageMode = drawable ? MTLStorageModePrivate : MTLStorageModeShared;
        host.usage = drawable ? (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget) : desc.usage;
        const size_t pitch = readbackPitch(w);
        id<MTLBuffer> buffer = [self newLayerReadback:pitch * h];
        if (!buffer)
            return nil;
        const auto wire = rgfxTextureDescriptorFromMTL(host);
        auto &serializer = _ctx->serializer;
        RgfxSurfaceFacts facts{};
        facts.surface_pixel_format = IOSurfaceGetPixelFormat(surface);
        facts.width = w;
        facts.height = h;
        const auto bufferId = [(RgfxBuffer *)buffer rgfxObjId];
        const auto created = drawable
            ? serializer.createTexture(wire, 0, 0, RgfxSerializer::kDefaultAddressAlign, w * h * 4)
            : serializer.createTextureFromIOSurface(bufferId, 0, pitch, IOSurfaceGetID(surface),
                                                     0, wire, RGFX_SURFACE_NO_WRITERS, facts);
        if (!created.resource_id || serializer.refused(created))
            return nil;
        auto *texture = [[JKSurfaceTexture alloc] initWithObjId:created.obj_id
                                                    gpuAddress:created.gpu_address
                                                    resourceId:created.resource_id
                                                    descriptor:rgfxTextureDescriptorFromMTL(desc)
                                                        device:self serializer:&serializer];
        [texture rgfxTakeDescriptor:desc];
        [texture attachSurface:surface];
        if (drawable) {
            texture.readback = buffer;
            if (texture && !srgb && pitch * h > capacity && _discovery && _discovery->pooled &&
                jk::ProviderLink().supportsOutput(_discovery->endpoint, w, h) &&
                !transport->bindOutput(created.obj_id,bufferId,static_cast<uint32_t>(w),static_cast<uint32_t>(h)))
                return nil;
        } else if (texture) {
            texture.sourceCopy = buffer;
            transport->importSurface(surface, created.obj_id, bufferId, pitch, target);
        }
        return texture;
    }
}
#endif

#if JK_IOGPU_BASE
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
                                  error:(NSError **)error {
    return [self newLibraryWithSource:source options:options compilerTask:nil error:error];
}

- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
                           compilerTask:(id)task error:(NSError **)error {
    return RgfxCompileOverMetal(^id<MTLLibrary>(NSError *__autoreleasing *err) {
        return [super newLibraryWithSource:source options:options compilerTask:task error:err];
    }, ^id<MTLLibrary>(dispatch_data_t bytes, NSError *__autoreleasing *err) {
        return [self newLibraryWithData:bytes error:err];
    }, error);
}
#endif

#if JK_IOGPU_BASE
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    NSData *data = RgfxLibraryFileData(RgfxLibraryFilePath(url), error);
    if (!data)
        return nil;
    auto bytes = dispatch_data_create(data.bytes, data.length, nullptr, ^{ (void)data; });
    RgfxLibrary *library = (RgfxLibrary *)[self newLibraryWithData:bytes error:error];
    [library rgfxSetMadeFromURL:url];
    return library;
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)file error:(NSError **)error {
    return [self newLibraryWithURL:[NSURL fileURLWithPath:file] error:error];
}
#endif

- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    static const uint8_t supported[] = {
#include "build/Paint.inc"
    };
    const void *bytes = nullptr;
    size_t length = 0;
    __attribute__((objc_precise_lifetime)) dispatch_data_t mapping =
        data ? dispatch_data_create_map(data, &bytes, &length) : nil;
    if (mapping) {
        const auto *slice = static_cast<const uint8_t *>(bytes);
        rgfxMetallibAirSlice(slice, length);
        bytes = slice;
    }
    const bool fixed = mapping && length == sizeof(supported) && !std::memcmp(bytes, supported, length);
    uint64_t fileLength = 0;
    if (mapping && length >= 88 && !std::memcmp(bytes, "MTLB", 4))
        std::memcpy(&fileLength, static_cast<const uint8_t *>(bytes) + 16, 8);
    const bool candidate = !fixed && _discovery && _discovery->pooled && length >= 88 &&
        fileLength == length && length <= jk::WindowTransport::libraryLimit - sizeof(RgfxLibraryCreate) &&
        (length <= 16384 - sizeof(RgfxLibraryCreate) || jk::ProviderLink().supportsLibraries(_discovery->endpoint));
    @synchronized(self) {
        const bool ready = (fixed || candidate) && [self jkPrepareResource:"library"];
        const bool runtime = candidate && ready && _rings &&
            jk::ProviderLink().supportsDraw(_discovery->endpoint);
        if (!ready || (_libraryBytes && !(_runtime && runtime)) || (!fixed && !runtime)) {
            os_log_error(OS_LOG_DEFAULT,"JKGPU_LIBRARY_DECLINED bytes=%{public}zu declared=%{public}llu",
                         length,fileLength);
            std::fprintf(stderr, "METAL_LIBRARY_DECLINED bytes=%zu declared=%llu\n", length, fileLength);
            if (error)
                *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:nil];
            return nil;
        }
        uint32_t status = 0;
        auto *library = [RgfxLibrary libraryWithData:bytes length:length key:nullptr device:self
                                          serializer:&_ctx->serializer status:&status];
        if (!library || status != RGFX_STATUS_OK) {
            const bool refused = status == RGFX_STATUS_REFUSED;
            if (refused)
                std::fprintf(stderr, "METAL_LIBRARY_REFUSED bytes=%zu\n", length);
            if (error)
                *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                             code:refused ? MTLLibraryErrorUnsupported : MTLLibraryErrorInternal
                                         userInfo:nil];
            return nil;
        }
        _libraryBytes = length;
        _runtime = runtime;
        if (_runtime)
            _ctx->connection.local->useRuntimeLibrary();
        if (error)
            *error = nil;
        return library;
    }
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                                            error:(NSError **)error {
    const auto format = desc.colorAttachments[0].pixelFormat;
    const auto validName = [](NSString *name) {
        if (!name.length || name.length > 255 || ![name canBeConvertedToEncoding:NSASCIIStringEncoding])
            return false;
        for (NSUInteger i = 0; i < name.length; ++i) {
            const auto c = [name characterAtIndex:i];
            if (!(('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') ||
                  ('0' <= c && c <= '9') || c == '_'))
                return false;
        }
        return true;
    };
    @synchronized(self) {
        const bool named = _runtime
            ? validName(desc.vertexFunction.name) && validName(desc.fragmentFunction.name)
            : [desc.vertexFunction.name isEqualToString:@"cover"] && [desc.fragmentFunction.name isEqualToString:@"paint"];
        bool simple = true;
        if (_runtime) {
            const auto depth = desc.depthAttachmentPixelFormat;
            const bool depthOK = depth == MTLPixelFormatInvalid ||
                ((depth == MTLPixelFormatDepth16Unorm || depth == MTLPixelFormatDepth32Float) &&
                 _discovery && _discovery->pooled && jk::ProviderLink().supportsDepth(_discovery->endpoint));
            auto *a = desc.colorAttachments[0];
            const bool blend = !a.blendingEnabled ||
                (a.rgbBlendOperation == MTLBlendOperationAdd && a.alphaBlendOperation == MTLBlendOperationAdd &&
                 a.sourceRGBBlendFactor == MTLBlendFactorOne && a.sourceAlphaBlendFactor == MTLBlendFactorOne &&
                 a.destinationRGBBlendFactor == MTLBlendFactorOneMinusSourceAlpha &&
                 a.destinationAlphaBlendFactor == MTLBlendFactorOneMinusSourceAlpha);
            simple = [desc.label lengthOfBytesUsingEncoding:NSUTF8StringEncoding] <= 128 &&
                     desc.rasterSampleCount == 1 && depthOK &&
                     desc.stencilAttachmentPixelFormat == MTLPixelFormatInvalid &&
                     blend &&
                     desc.colorAttachments[0].writeMask == MTLColorWriteMaskAll;
            for (NSUInteger i = 1; i < 8; ++i)
                simple &= desc.colorAttachments[i].pixelFormat == MTLPixelFormatInvalid;
            // Tahoe 即使未设置顶点布局也会返回描述对象，和 Reims 一样只计实际启用的项目。
            MTLVertexDescriptor *layout = desc.vertexDescriptor;
            for (NSUInteger i = 0; layout && simple && i < 31; ++i) {
                if (layout.layouts[i].stride)
                    simple = i < 8 && layout.layouts[i].stride <= 256 &&
                             layout.layouts[i].stepFunction == MTLVertexStepFunctionPerVertex && layout.layouts[i].stepRate == 1;
                if (layout.attributes[i].format)
                    simple &= i < 8 && layout.attributes[i].bufferIndex < 8;
            }
        }
        if (!_queue || !_libraryBytes || (_pipeline && !_runtime) || desc.vertexFunction.device != self ||
            desc.fragmentFunction.device != self || !named || !simple ||
            (format != MTLPixelFormatBGRA8Unorm && !(_runtime && format == MTLPixelFormatBGRA8Unorm_sRGB))) {
            if (error)
                *error = [NSError errorWithDomain:@"local.jk.JKWindow.Pipeline" code:1 userInfo:nil];
            return nil;
        }
        auto *state = [RgfxRenderPipelineState renderPipelineStateWithDescriptor:desc
                                                                          device:self
                                                                      serializer:&_ctx->serializer
                                                                           error:error];
        if (!state)
            return nil;
        auto answer = _ctx->connection.reflection;
        require(answer.header.type == RGFX_EVT_PIPELINE_REFLECTION && answer.header.size == sizeof(answer) &&
                    answer.header.seqno && answer.obj_id == state.rgfxObjId &&
                    answer.kind == RGFX_PIPELINE_KIND_RENDER &&
                    (answer.status == RGFX_PIPELINE_OK ||
                     (_rings && answer.status == RGFX_PIPELINE_REFUSED && !answer.gpu_resource_id)),
                "宿主管线反射回复错误");
        // 设备服务还会发送块授权等控制命令，控制环序号与客体客户端的请求序号独立。
        answer.header.seqno = state.rgfxSeqno;
        RgfxReplyReader replies;
        [state rgfxRegisterWithReplyReader:&replies];
        replies.deliver(&answer, sizeof(answer));
        if (state.rgfxRefused) {
            std::fprintf(stderr, "METAL_PIPELINE_REFUSED object=%llu\n", answer.obj_id);
            if (error)
                *error = [NSError errorWithDomain:@"local.jk.JKWindow.Pipeline" code:2
                                         userInfo:@{NSLocalizedDescriptionKey: @"宿主 GPU 未能创建绘制管线"}];
            return nil;
        }
        require(!state.rgfxRefused && state.gpuResourceID._impl == answer.gpu_resource_id &&
                    state.maxTotalThreadsPerThreadgroup == answer.max_total_threads_per_threadgroup,
                "管线反射与 Metal 对象不一致");
        std::fprintf(stderr, "METAL_PIPELINE library_bytes=%zu object=%llu resource=%llu threads=%llu\n",
                     static_cast<size_t>(_libraryBytes), answer.obj_id, answer.gpu_resource_id, answer.max_total_threads_per_threadgroup);
        std::fprintf(stderr, "METAL_REFLECTION identifier=%llu\n", answer.unique_identifier);
        _pipeline = true;
        return state;
    }
}

- (void)finish {
    _ctx->drain();
    _secondQueue = nil;
    _queue = nil;
    _queueClaimed = false;
    _ctx = nullptr;
    _caps = _discovery ? &_discovery->caps : nullptr;
}
@end

namespace {
static void runQueue(Connection &connection, Notifications &notifications, uint8_t *window,
                     uint8_t seed, const Profile &profile, JKMetalWork work, JKWindowDevice *device) {
    Context ctx(connection, notifications, window, profile);
    uint64_t expected;
    @autoreleasepool {
        require([device bindContext:&ctx], "Metal 设备创建");
        @autoreleasepool {
            expected = work(device, seed, connection.present);
        }
        [device finish];
    }
    require(ctx.serializer.postWaitingDestroys() && ctx.lifecycle.flushLater(), "资源释放");
    require(expected > 0 && connection.request(UINT32_MAX) == expected, "命令总数");
}
static bool runWindow(uint8_t *p, const char *mode, JKMetalWork work, JKWindowDevice *device,
                      bool present = false, bool batch = true) {
    jk::WindowTransport local(p, STDIN_FILENO, STDOUT_FILENO, batch);
    Notifications notifications{-1};
    notifications.local = &local;
    Connection connection;
    connection.local = &local;
    connection.present = present;
    Profile profile{};
    const auto seed = local.start(&profile, sizeof(profile));
    require(seed != 0, "本地会话未完成握手");
    runQueue(connection, notifications, p, seed, profile, work, device);
    std::fprintf(stderr, "METAL_WINDOW mode=%s bytes=%d\n", mode, JK_WINDOW_SIZE);
    return true;
}

static JKWindowDevice *openMapped(bool accelerator, int &status) {
    status = 3;
    auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_SERVICE));
    if (!service) {
        std::fprintf(stderr, "JKVgpuBridge 未注册\n");
        return nil;
    }
    require(![[JKWindowDevice alloc] initWithAcceleratorPort:service], "不能以桥接服务冒充加速器");
    JKWindowDevice *device = nil;
    if (accelerator) {
        io_iterator_t it = IO_OBJECT_NULL;
        require(IORegistryEntryGetChildIterator(service, kIOServicePlane, &it) == KERN_SUCCESS,
                "无法枚举桥接服务的子设备");
        unsigned found = 0;
        while (auto child = IOIteratorNext(it)) {
            if (IOObjectConformsTo(child, JK_ACCELERATOR)) {
                ++found;
                if (found == 1)
                    device = [[JKWindowDevice alloc] initMappedAccelerator:child];
            }
            IOObjectRelease(child);
        }
        IOObjectRelease(it);
        if (!found) {
            IOObjectRelease(service);
            std::fprintf(stderr, "JKVgpuAccelerator 未附加\n");
            return nil;
        }
        require(found == 1 && device, "加速器服务重复或连接失败");
    } else {
        device = [[JKWindowDevice alloc] initWithBridgePort:service];
    }
    IOObjectRelease(service);
    status = 4;
    if (!device || !device.window)
        return nil;
    status = 0;
    return device;
}

static int runMapped(bool accelerator, bool present, JKMetalWork work, bool batch = true) {
    int status = 0;
    JKWindowDevice *device = openMapped(accelerator, status);
    if (!device)
        return status;
    runWindow(device.window, accelerator ? "accelerator" : "iokit", work, device, present, batch);
    require([device closeWindow], "释放驱动映射");
    std::fprintf(stderr, "IOKit ABI=%d bytes=%d\nRGFXPASS\n", JK_ABI, JK_WINDOW_SIZE);
    return 0;
}

static int runSession(const char *mode, JKMetalWork work) {
    if (!std::strcmp(mode, "--iokit-serial"))
        return runMapped(false, false, work, false);
    if (!std::strcmp(mode, "--accelerator-serial"))
        return runMapped(true, false, work, false);
    if (!std::strcmp(mode, "--iokit-present") || !std::strcmp(mode, "--iokit-window"))
        return runMapped(false, !std::strcmp(mode, "--iokit-present"), work);
    if (!std::strcmp(mode, "--accelerator-present") || !std::strcmp(mode, "--accelerator-window"))
        return runMapped(true, !std::strcmp(mode, "--accelerator-present"), work);
    if (!std::strcmp(mode, "--ram-window")) {
        alignas(64) std::array<uint8_t, JK_WINDOW_SIZE> window{};
        runWindow(window.data(), "ram", work, [JKWindowDevice new]);
        std::fprintf(stderr, "RGFXPASS\n");
        return 0;
    }
    require(std::atoi(mode) > 2, "中断管道");
    Notifications notifications{std::atoi(mode)};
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
    Profile profile{};
    transfer(&profile, sizeof(profile), false);
    runQueue(connection, notifications, p + base, static_cast<uint8_t>(seed), profile, work, [JKWindowDevice new]);
    require(munmap(p, length) == 0, "共享区释放");
    std::fprintf(stderr, "RGFXPASS\n");
    return 0;
}
}
