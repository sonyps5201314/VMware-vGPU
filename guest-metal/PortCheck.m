#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "Accelerator.h"
#include "Window.h"
#include "RgfxUserClientABI.hpp"

@protocol AcceleratorEntry
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

static io_service_t findAccelerator(uint64_t *parentID, uint64_t *entryID) {
    io_service_t parent = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_SERVICE));
    if (!parent)
        return IO_OBJECT_NULL;
    io_iterator_t children = IO_OBJECT_NULL;
    io_service_t found = IO_OBJECT_NULL;
    if (IORegistryEntryGetRegistryEntryID(parent, parentID) == KERN_SUCCESS &&
        IORegistryEntryGetChildIterator(parent, kIOServicePlane, &children) == KERN_SUCCESS) {
        io_service_t child;
        while ((child = IOIteratorNext(children))) {
            if (IOObjectConformsTo(child, JK_ACCELERATOR) && IOObjectConformsTo(child, "IOAccelerator") &&
                IORegistryEntryGetRegistryEntryID(child, entryID) == KERN_SUCCESS) {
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
    IOObjectRelease(parent);
    return found;
}

static uint32_t openAndClose(io_service_t entry, uint32_t type) {
    io_connect_t link = IO_OBJECT_NULL;
    kern_return_t rc = IOServiceOpen(entry, mach_task_self(), type, &link);
    if (rc == KERN_SUCCESS && IOServiceClose(link) != KERN_SUCCESS)
        return kIOReturnError;
    return (uint32_t)rc;
}

int main(int argc, char **argv) {
    alarm(15);
    @autoreleasepool {
        if (argc != 2)
            return 2;
        uint64_t parent = 0, entry = 0;
        io_service_t port = findAccelerator(&parent, &entry);
        if (!port)
            return 3;
        NSBundle *bundle = [NSBundle bundleWithPath:[NSString stringWithUTF8String:argv[1]]];
        NSError *error = nil;
        if (![bundle loadAndReturnError:&error])
            return 4;
        Class cls = bundle.principalClass;
        if (!cls || ![NSStringFromClass(cls) isEqualToString:@"RgfxMetalDevice"] ||
            [NSBundle bundleForClass:cls] != bundle ||
            ![cls instancesRespondToSelector:@selector(initWithAcceleratorPort:)])
            return 5;
        const uint32_t native = openAndClose(port, JK_ACCEL_CONNECTION);
        const uint32_t baseStatus = openAndClose(port, JK_IOGPU_DEVICE_TYPE);
        const uint32_t upstream = openAndClose(port, kRgfxAccelUserClientType);
        fprintf(stderr, "PortCheck pid=%d native=0x%x upstream=0x%x\n", getpid(), native, upstream);
        BOOL initialized = NO;
        NSString *exceptionName = @"";
        @try {
            @autoreleasepool {
                id<AcceleratorEntry> device = [(id<AcceleratorEntry>)[cls alloc] initWithAcceleratorPort:port];
                initialized = device != nil;
            }
        } @catch (NSException *exception) {
            exceptionName = exception.name;
        }
        const uint32_t reopened = openAndClose(port, JK_ACCEL_CONNECTION);
        IOObjectRelease(port);
        NSDictionary *info = @{
            @"pid": @(getpid()), @"class": NSStringFromClass(cls),
            @"base": NSStringFromClass([cls superclass]), @"parent": @(parent), @"entry": @(entry),
            @"bridge_type": @(JK_ACCEL_CONNECTION), @"bridge_status": @(native),
            @"base_type": @(JK_IOGPU_DEVICE_TYPE), @"base_status": @(baseStatus),
            @"base_unsupported": @(baseStatus == (uint32_t)kIOReturnUnsupported),
            @"upstream_type": @(kRgfxAccelUserClientType), @"upstream_status": @(upstream),
            @"upstream_unsupported": @(upstream == (uint32_t)kIOReturnUnsupported),
            @"initialized": @(initialized), @"exception": exceptionName,
            @"reopen_status": @(reopened), @"system_devices": @(MTLCopyAllDevices().count),
            @"default_device": @(MTLCreateSystemDefaultDevice() != nil)
        };
        NSData *data = [NSJSONSerialization dataWithJSONObject:info options:0 error:&error];
        return data && fwrite(data.bytes, 1, data.length, stdout) == data.length ? 0 : 6;
    }
}
