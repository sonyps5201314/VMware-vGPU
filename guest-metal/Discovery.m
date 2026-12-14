#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Tahoe 的 IOKit 导出此函数，CLT 的用户态头文件未提供声明。
extern IOReturn IOAccelFindAccelerator(io_service_t framebuffer, io_service_t *accelerator,
                                       UInt32 *index);

static NSMutableArray *events;

static uint64_t registryID(io_service_t service) {
    uint64_t value = 0;
    if (service)
        IORegistryEntryGetRegistryEntryID(service, &value);
    return value;
}

static NSArray *registry(const char *name) {
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(name), &iter))
        return nil;
    NSMutableArray *entries = [NSMutableArray array];
    io_service_t item;
    while ((item = IOIteratorNext(iter))) {
        uint64_t key = 0, parentID = 0;
        io_name_t cls = {0};
        io_registry_entry_t parent = IO_OBJECT_NULL;
        IORegistryEntryGetRegistryEntryID(item, &key);
        IOObjectGetClass(item, cls);
        if (!IORegistryEntryGetParentEntry(item, kIOServicePlane, &parent)) {
            IORegistryEntryGetRegistryEntryID(parent, &parentID);
            IOObjectRelease(parent);
        }
        NSMutableDictionary *row = [@{@"class": @(cls), @"id": @(key), @"parent": @(parentID)} mutableCopy];
        if (IOObjectConformsTo(item, "IOFramebuffer")) {
            io_service_t accelerator = IO_OBJECT_NULL;
            UInt32 index = 0;
            IOReturn result = IOAccelFindAccelerator(item, &accelerator, &index);
            row[@"lookup"] = @{@"status": @((uint32_t)result), @"accelerator": @(registryID(accelerator)),
                               @"index": @(index)};
            if (accelerator)
                IOObjectRelease(accelerator);
        }
        io_string_t path = {};
        if (IORegistryEntryGetPath(item, kIOServicePlane, path) == KERN_SUCCESS)
            row[@"path"] = @(path);
        for (NSString *property in @[@"MetalPluginName", @"MetalPluginClassName", @"IOMatchCategory",
                                      @"IOAccelTypes", @"IOAccelIndex"]) {
            id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(
                item, (__bridge CFStringRef)property, kCFAllocatorDefault, 0));
            if ([value isKindOfClass:NSString.class] || [value isKindOfClass:NSNumber.class])
                row[property] = value;
        }
        [entries addObject:row];
        IOObjectRelease(item);
    }
    IOObjectRelease(iter);
    return entries;
}

static void changes(void *context, io_iterator_t iter) {
    @autoreleasepool {
        io_service_t item;
        while ((item = IOIteratorNext(iter))) {
            uint64_t key = 0;
            IORegistryEntryGetRegistryEntryID(item, &key);
            @synchronized (events) {
                [events addObject:@{@"event": [NSString stringWithUTF8String:context], @"id": @(key)}];
            }
            IOObjectRelease(item);
        }
    }
}

static NSDictionary *describe(id<MTLDevice> dev) {
    if (!dev)
        return @{};
    return @{@"id": @(dev.registryID), @"name": dev.name ?: @"",
             @"class": NSStringFromClass(dev.class), @"bundle": [NSBundle bundleForClass:dev.class].bundleIdentifier ?: @""};
}

static NSArray *describeAll(NSArray<id<MTLDevice>> *devices) {
    NSMutableArray *rows = [NSMutableArray array];
    for (id<MTLDevice> dev in devices)
        [rows addObject:describe(dev)];
    return rows;
}

static BOOL sample(NSArray *initial) {
    NSArray *framebuffers = registry("IOFramebuffer");
    NSArray *accelerators = registry("IOAccelerator");
    NSArray *gpus = registry("IOGPU");
    if (!framebuffers || !accelerators || !gpus)
        return NO;
    uint32_t count = 0;
    CGDirectDisplayID ids[16] = {};
    CGError rc = CGGetActiveDisplayList(16, ids, &count);
    NSMutableArray *displays = [NSMutableArray array];
    if (rc == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; ++i) {
            [displays addObject:@{@"id": @(ids[i]), @"main": @(CGDisplayIsMain(ids[i])),
                                  @"framebuffer": @(registryID(CGDisplayIOServicePort(ids[i]))),
                                  @"width": @(CGDisplayPixelsWide(ids[i])), @"height": @(CGDisplayPixelsHigh(ids[i])),
                                  @"gpu": describe(CGDirectDisplayCopyCurrentMetalDevice(ids[i]))}];
        }
    }
    NSDictionary *primary = describe(MTLCreateSystemDefaultDevice());
    NSArray *all = describeAll(MTLCopyAllDevices());
    NSArray *notifications;
    @synchronized (events) {
        notifications = [events copy];
    }
    NSDictionary *result = @{@"pid": @(getpid()), @"framebuffers": framebuffers,
        @"accelerators": accelerators, @"iogpu": gpus, @"devices": all, @"default": primary,
        @"initial": initial, @"events": notifications, @"display_status": @(rc), @"displays": displays};
    NSData *json = [NSJSONSerialization dataWithJSONObject:result options:0 error:NULL];
    if (!json || fwrite(json.bytes, 1, json.length, stdout) != json.length)
        return NO;
    return fputc('\n', stdout) != EOF && !fflush(stdout);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--devices-only")) {
            alarm(12);
            NSDictionary *status = @{@"pid": @(getpid()), @"devices": describeAll(MTLCopyAllDevices()),
                @"default": describe(MTLCreateSystemDefaultDevice())};
            NSData *json = [NSJSONSerialization dataWithJSONObject:status options:0 error:NULL];
            return json && fwrite(json.bytes, 1, json.length, stdout) == json.length ? 0 : 1;
        }
        const BOOL monitor = argc == 2 && !strcmp(argv[1], "--watch");
        if (!monitor && argc != 1)
            return 2;
        alarm(240);
        events = [NSMutableArray array];
        IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
        if (!port)
            return 3;
        dispatch_queue_t queue = dispatch_queue_create("local.metal.observer", DISPATCH_QUEUE_SERIAL);
        IONotificationPortSetDispatchQueue(port, queue);
        io_iterator_t add = IO_OBJECT_NULL, remove = IO_OBJECT_NULL;
        if (IOServiceAddMatchingNotification(port, kIOFirstMatchNotification, IOServiceMatching("IOAccelerator"),
                                             changes, "match", &add) ||
            IOServiceAddMatchingNotification(port, kIOTerminatedNotification, IOServiceMatching("IOAccelerator"),
                                             changes, "terminated", &remove))
            return 4;
        changes("match", add);
        changes("terminated", remove);
        id<NSObject> token = nil;
        NSArray *initial = describeAll(MTLCopyAllDevicesWithObserver(&token,
            ^(id<MTLDevice> dev, MTLDeviceNotificationName event) {
                @synchronized (events) {
                    [events addObject:@{@"event": event, @"id": @(dev.registryID)}];
                }
            }));
        do {
            @autoreleasepool {
                if (!sample(initial))
                    return 5;
            }
        } while (monitor && getchar() == 'S');
        if (token)
            MTLRemoveDeviceObserver(token);
        IONotificationPortDestroy(port);
        IOObjectRelease(add);
        IOObjectRelease(remove);
        return 0;
    }
}
