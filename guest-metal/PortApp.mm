#import "Workload.h"
#import <IOKit/IOKitLib.h>
#include "Accelerator.h"
#include "MetalNode.h"
#include "Window.h"
#include <cstdio>
#include <cstring>
#include <unistd.h>

@protocol AcceleratorEntry
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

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

int main(int argc, char **argv) {
    alarm(90);
    @autoreleasepool {
        NSBundle *app = NSBundle.mainBundle;
        const bool decline = argc == 3 && !std::strcmp(argv[1], "--expect-decline");
        const bool metal = [[app objectForInfoDictionaryKey:@"TestIOGPU"] boolValue];
        if ((!decline && ![app.bundleIdentifier isEqualToString:@"local.jk.PortTest"]) ||
            !freopen("/dev/null", "r", stdin) || !freopen("/dev/null", "w", stdout))
            return 2;
        std::fprintf(stderr, "METAL_APP pid=%d detached=1\n", getpid());
        NSNumber *seed = [app objectForInfoDictionaryKey:@"TestSeed"];
        NSString *path = decline ? [NSString stringWithUTF8String:argv[2]] :
            [app.builtInPlugInsPath stringByAppendingPathComponent:metal ? @"JKIOGPU.bundle" : @"JKWindow.bundle"];
        NSBundle *bundle = [NSBundle bundleWithPath:path];
        NSError *error = nil;
        if ((!decline && (seed.intValue < 1 || seed.intValue > 127)) || ![bundle loadAndReturnError:&error])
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
            io_service_t port = acceleratorPort(metal);
            uint64_t entry = 0;
            if (!port || IORegistryEntryGetRegistryEntryID(port, &entry) != KERN_SUCCESS || !entry)
                return 5;
            id<MTLDevice> device = (id<MTLDevice>)[(id<AcceleratorEntry>)[cls alloc]
                                                            initWithAcceleratorPort:port];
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
            released = device;
            @autoreleasepool {
                commands = drawSession(device, bundle, seed.unsignedCharValue, true);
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
