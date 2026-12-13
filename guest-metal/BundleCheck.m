#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>

static int published(const char *name) {
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(name), &iterator) != KERN_SUCCESS)
        return -1;
    int count = 0;
    io_service_t service;
    while ((service = IOIteratorNext(iterator))) {
        count++;
        IOObjectRelease(service);
    }
    IOObjectRelease(iterator);
    return count;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2)
            return 2;
        NSArray<id<MTLDevice>> *before = MTLCopyAllDevices();
        if (!strcmp(argv[1], "--inventory")) {
            NSDictionary *result = @{
                @"metal_devices" : @(before.count),
                @"default_registry_id" : @(MTLCreateSystemDefaultDevice().registryID),
                @"ioaccelerators" : @(published("IOAccelerator")),
                @"iogpu" : @(published("IOGPU")),
                @"jk_metal" : @(published("JKVgpuMetal"))
            };
            NSData *json = [NSJSONSerialization dataWithJSONObject:result options:0 error:NULL];
            return json && fwrite(json.bytes, 1, json.length, stdout) == json.length ? 0 : 5;
        }
        NSBundle *plugin = [NSBundle bundleWithPath:[NSString stringWithUTF8String:argv[1]]];
        NSError *error = nil;
        if (![plugin loadAndReturnError:&error]) {
            NSLog(@"加载测试目录中的 Metal 插件失败 %@", error);
            return 3;
        }
        Class device = plugin.principalClass;
        if (!device || [NSBundle bundleForClass:device] != plugin ||
            ![NSStringFromClass(device) isEqualToString:@"RgfxMetalDevice"])
            return 4;
        io_service_t accelerator =
            IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RgfxAccelerator"));
        NSDictionary *status = @{
            @"bundle" : plugin.bundleIdentifier,
            @"class" : NSStringFromClass(device),
            @"superclass" : NSStringFromClass([device superclass]),
            @"metal_protocol" : @([device conformsToProtocol:@protocol(MTLDevice)]),
            @"accelerator" : @(accelerator != IO_OBJECT_NULL),
            @"devices_before" : @(before.count),
            @"devices_after" : @(MTLCopyAllDevices().count),
            @"system_default" : @(MTLCreateSystemDefaultDevice() != nil)
        };
        if (accelerator)
            IOObjectRelease(accelerator);
        NSData *data = [NSJSONSerialization dataWithJSONObject:status options:0 error:&error];
        if (!data || fwrite(data.bytes, 1, data.length, stdout) != data.length)
            return 5;
        return 0;
    }
}
