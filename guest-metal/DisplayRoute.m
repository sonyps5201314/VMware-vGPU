#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <unistd.h>

// 只用于 Tahoe x86_64 的显示诊断，普通 Metal 客户端不链接此文件。
@protocol DevicePort
- (mach_port_t)acceleratorPort;
@end

extern IOReturn IOAccelFindAccelerator(io_service_t, io_service_t *, UInt32 *);
typedef int (*DisplayLookup)(CGDirectDisplayID, mach_port_t *, UInt32 *);

static uint64_t entry(io_service_t port) {
    uint64_t value = 0;
    if (port && IORegistryEntryGetRegistryEntryID(port, &value) != KERN_SUCCESS)
        return 0;
    return value;
}

int main(void) {
    @autoreleasepool {
        alarm(4);
        if (@available(macOS 26, *)) {
            if (NSProcessInfo.processInfo.operatingSystemVersion.majorVersion != 26)
                return 2;
        } else {
            return 2;
        }
        DisplayLookup lookup = (DisplayLookup)dlsym(RTLD_DEFAULT, "SLSAcceleratorForDisplayNumber");
        if (!lookup)
            return 3;
        CGDirectDisplayID display = CGMainDisplayID();
        io_service_t fb = CGDisplayIOServicePort(display), route = IO_OBJECT_NULL;
        if (!fb)
            return 4;
        UInt32 index = 0, screenIndex = 0;
        mach_port_t screen = MACH_PORT_NULL;
        IOReturn status = IOAccelFindAccelerator(fb, &route, &index);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        BOOL hasPort = [device respondsToSelector:@selector(acceleratorPort)];
        mach_port_t port = hasPort ? [(id<DevicePort>)device acceleratorPort] : MACH_PORT_NULL;
        int result = lookup(display, &screen, &screenIndex);
        id<MTLDevice> current = CGDirectDisplayCopyCurrentMetalDevice(display);
        NSDictionary *sample = @{
            @"pid": @(getpid()), @"display": @(display), @"framebuffer": @(entry(fb)),
            @"iokit": @{@"status": @((uint32_t)status), @"port": @(route),
                        @"entry": @(entry(route)), @"index": @(index)},
            @"default": @{@"registry": @(device.registryID), @"selector": @(hasPort),
                          @"port": @(port), @"entry": @(entry(port))},
            @"screen": @{@"status": @(result), @"port": @(screen),
                         @"entry": @(entry(screen)), @"index": @(screenIndex)},
            @"current": @(current.registryID)
        };
        NSData *json = [NSJSONSerialization dataWithJSONObject:sample options:0 error:NULL];
        if (route)
            IOObjectRelease(route);
        return json && fwrite(json.bytes, 1, json.length, stdout) == json.length ? 0 : 5;
    }
}
