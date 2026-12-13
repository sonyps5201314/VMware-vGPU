#import "Workload.h"
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#include "Accelerator.h"
#include "MetalNode.h"
#include "Catalog.h"
#include "Window.h"
#include <cstdio>
#include <chrono>
#include <cstring>
#include <unistd.h>

@protocol AcceleratorEntry
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

extern "C" IOReturn IOAccelFindAccelerator(io_service_t, io_service_t *, UInt32 *);

static io_service_t primaryPort() {
    const CGDirectDisplayID screen = CGMainDisplayID();
    io_service_t framebuffer = CGDisplayIOServicePort(screen), accelerator = IO_OBJECT_NULL;
    uint64_t fb = 0, entry = 0;
    UInt32 index = 0;
    if (!framebuffer || IORegistryEntryGetRegistryEntryID(framebuffer, &fb) != KERN_SUCCESS ||
        IOAccelFindAccelerator(framebuffer, &accelerator, &index) != kIOReturnSuccess ||
        !accelerator)
        return IO_OBJECT_NULL;
    if (index || !IOObjectConformsTo(accelerator, JK_PUBLISHED) ||
        IORegistryEntryGetRegistryEntryID(accelerator, &entry) != KERN_SUCCESS) {
        IOObjectRelease(accelerator);
        return IO_OBJECT_NULL;
    }
    std::fprintf(stderr, "METAL_DISPLAY screen=%u framebuffer=%llu accelerator=%llu index=%u\n",
                 screen, fb, entry, index);
    return accelerator;
}

static io_service_t acceleratorPort(bool metal) {
    auto bridge = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_SERVICE));
    if (!bridge)
        return IO_OBJECT_NULL;
    io_iterator_t children = IO_OBJECT_NULL;
    io_service_t found = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(bridge, kIOServicePlane, &children) == KERN_SUCCESS) {
        while (auto child = IOIteratorNext(children)) {
            if (IOObjectConformsTo(child, metal ? JK_METAL_SERVICE : JK_ACCELERATOR) &&
                IOObjectConformsTo(child, "IOAccelerator")) {
                if (found) {
                    IOObjectRelease(found);
                    IOObjectRelease(child);
                    found = IO_OBJECT_NULL;
                    break;
                }
                found = child;
            } else {
                IOObjectRelease(child);
            }
        }
        IOObjectRelease(children);
    }
    IOObjectRelease(bridge);
    return found;
}

static io_service_t publishedPort(unsigned mode) {
    if (mode == JK_PUBLISH_DISPLAY)
        return primaryPort();
    io_iterator_t iter = IO_OBJECT_NULL;
    if (mode == JK_ATTACH_ONLY) {
        auto parent = acceleratorPort(true);
        if (!parent)
            return IO_OBJECT_NULL;
        const auto rc = IORegistryEntryGetChildIterator(parent, kIOServicePlane, &iter);
        IOObjectRelease(parent);
        if (rc != KERN_SUCCESS)
            return IO_OBJECT_NULL;
    } else if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"),
                                             &iter) != KERN_SUCCESS) {
        return IO_OBJECT_NULL;
    }
    io_service_t result = IO_OBJECT_NULL;
    while (auto child = IOIteratorNext(iter)) {
        if (IOObjectConformsTo(child, JK_PUBLISHED)) {
            if (result) {
                IOObjectRelease(result);
                IOObjectRelease(child);
                result = IO_OBJECT_NULL;
                break;
            }
            result = child;
        } else {
            IOObjectRelease(child);
        }
    }
    IOObjectRelease(iter);
    return result;
}

static bool checkDeviceLimits(id device) {
    SEL name = NSSelectorFromString(@"initLimits");
    NSMethodSignature *signature = [device methodSignatureForSelector:name];
    if (!signature || signature.numberOfArguments != 2 || std::strcmp(signature.methodReturnType, "v"))
        return false;
    std::fprintf(stderr, "METAL_LIMITS_BEGIN result=%s\n", signature.methodReturnType);
    @try {
        NSInvocation *call = [NSInvocation invocationWithMethodSignature:signature];
        call.selector = name;
        [call invokeWithTarget:device];
    } @catch (NSException *exception) {
        std::fprintf(stderr, "METAL_LIMITS_ERROR %s\n", exception.reason.UTF8String);
        return false;
    }
    std::fprintf(stderr, "METAL_LIMITS_OK\n");
    return true;
}

int main(int argc, char **argv) {
    alarm(90);
    @autoreleasepool {
        NSBundle *app = NSBundle.mainBundle;
        const bool hold = [[app objectForInfoDictionaryKey:@"TestHoldAfterCopies"] boolValue];
        if (hold || [[app objectForInfoDictionaryKey:@"TestLongCopies"] boolValue])
            alarm(360);
        const bool inspect = argc == 3 && !std::strcmp(argv[1], "--inspect-device");
        const bool offline = argc == 3 && !std::strcmp(argv[1], "--expect-offline");
        const bool decline = offline || (argc == 3 && !std::strcmp(argv[1], "--expect-decline"));
        const bool probe = decline || inspect;
        const bool metal = inspect || offline || [[app objectForInfoDictionaryKey:@"TestIOGPU"] boolValue];
        if ((!probe && ![app.bundleIdentifier isEqualToString:@"local.jk.PortTest"]) ||
            (!inspect && !hold && !freopen("/dev/null", "r", stdin)) || !freopen("/dev/null", "w", stdout))
            return 2;
        std::fprintf(stderr, "METAL_APP pid=%d detached=%d\n", getpid(), !inspect && !hold);
        NSNumber *seed = [app objectForInfoDictionaryKey:@"TestSeed"];
        NSString *path = probe ? [NSString stringWithUTF8String:argv[2]] :
            [app.builtInPlugInsPath stringByAppendingPathComponent:metal ? @"JKIOGPU.bundle" : @"JKWindow.bundle"];
        NSBundle *bundle = [NSBundle bundleWithPath:path];
        NSError *error = nil;
        if ((!probe && (seed.intValue < 1 || seed.intValue > 127)) || ![bundle loadAndReturnError:&error])
            return 3;
        Class cls = bundle.principalClass;
        if (!cls || [NSBundle bundleForClass:cls] != bundle ||
            ![cls instancesRespondToSelector:@selector(initWithAcceleratorPort:)])
            return 4;
        const bool appleBase = [NSStringFromClass([cls superclass]) isEqualToString:@"IOGPUMetalDevice"];
        if (!decline && appleBase != metal)
            return 9;
        std::fprintf(stderr, "METAL_CLASS name=%s base=%s\n", NSStringFromClass(cls).UTF8String,
                     NSStringFromClass([cls superclass]).UTF8String);
        __weak id<MTLDevice> released = nil;
        uint64_t commands = 0;
        @autoreleasepool {
            unsigned mode = [[app objectForInfoDictionaryKey:@"TestPublication"] unsignedIntValue];
            io_service_t port = mode ? publishedPort(mode) : acceleratorPort(metal);
            uint64_t entry = 0;
            if (!port || IORegistryEntryGetRegistryEntryID(port, &entry) != KERN_SUCCESS || !entry)
                return 5;
            const auto start = std::chrono::steady_clock::now();
            id<MTLDevice> device = (id<MTLDevice>)[(id<AcceleratorEntry>)[cls alloc]
                                                            initWithAcceleratorPort:port];
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count();
            std::fprintf(stderr, "METAL_OPEN entry=%llu elapsed_us=%lld ready=%d\n",
                         entry, static_cast<long long>(elapsed), device != nil);
            IOObjectRelease(port);
            if (decline) {
                if (device)
                    return 8;
                std::fprintf(stderr, "METAL_DECLINE entry=%llu\n", entry);
                return 0;
            }
            if (!device || !device.name.length || device.registryID != entry)
                return 6;
            std::fprintf(stderr, "METAL_PORT entry=%llu api=%llu\n", entry, device.registryID);
            if ([[app objectForInfoDictionaryKey:@"TestLimits"] boolValue] && !checkDeviceLimits(device))
                return 12;
            if (inspect) {
                auto threads = device.maxThreadsPerThreadgroup;
                NSString *name = device.name;
                std::fprintf(stderr, "METAL_NAME %s\n", name.UTF8String);
                std::fprintf(stderr, "METAL_INSPECT max_buffer=%lu threads_x=%lu threads_y=%lu threads_z=%lu\n",
                             device.maxBufferLength, threads.width, threads.height, threads.depth);
                std::fflush(stderr);
                if (getchar() != 'Q' || ![name isEqualToString:device.name] || device.registryID != entry)
                    return 10;
                const auto beginQueue = std::chrono::steady_clock::now();
                auto queue = [device newCommandQueue];
                const auto time = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - beginQueue).count();
                std::fprintf(stderr, "METAL_RECHECK elapsed_us=%lld ready=%d\n",
                             static_cast<long long>(time), queue != nil);
                return queue ? 11 : 0;
            }
            released = device;
            @autoreleasepool {
                const bool present = ![[app objectForInfoDictionaryKey:@"TestOffscreen"] boolValue];
                commands = drawSession(device, bundle, seed.unsignedCharValue, present);
            }
        }
        if (!commands || (!appleBase && released)) {
            std::fprintf(stderr, "METAL_UNRELEASED commands=%llu live=%d\n", commands, released != nil);
            return 7;
        }
        std::fprintf(stderr, "METAL_RELEASE commands=%llu released=%d\n", commands, released == nil);
        if (appleBase)
            std::fprintf(stderr, "METAL_WORK_DONE\n");
        else
            std::fprintf(stderr, "RGFXPASS\n");
        return 0;
    }
}
