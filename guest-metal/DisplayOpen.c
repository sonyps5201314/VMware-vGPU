#include "Catalog.h"
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// 仅连接本次发布的项目设备，独立于 Metal 和显示枚举程序。
int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    char *end = NULL;
    const uint64_t expected = strtoull(argv[1], &end, 10);
    if (*end || !expected)
        return 2;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(expected));
    if (!service)
        return 3;
    uint64_t entry = 0;
    if (!IOObjectConformsTo(service, JK_PUBLISHED) ||
        IORegistryEntryGetRegistryEntryID(service, &entry) != KERN_SUCCESS || entry != expected) {
        IOObjectRelease(service);
        return 4;
    }
    uint32_t mask = 0;
    const CFStringRef properties[] = {
        CFSTR("MetalPluginName"), CFSTR("MetalPluginClassName"), CFSTR("AcceleratorProperties"),
        CFSTR("IOAccelIndex"), CFSTR("IOAccelTypes"), CFSTR("IOAccelDisplayPipeCapabilities")
    };
    for (size_t i = 0; i < sizeof(properties) / sizeof(properties[0]); ++i) {
        CFTypeRef value = IORegistryEntryCreateCFProperty(service, properties[i], kCFAllocatorDefault, 0);
        if (value) {
            mask |= 1u << i;
            CFRelease(value);
        }
    }
    printf("{\"pid\":%d,\"entry\":%llu,\"property_mask\":%u,\"opens\":[", getpid(), entry, mask);
    for (uint32_t type = 4; type <= 5; ++type) {
        io_connect_t client = IO_OBJECT_NULL;
        kern_return_t status = IOServiceOpen(service, mach_task_self(), type, &client);
        printf("%s{\"type\":%u,\"result\":%u,\"handle\":%u}", type == 4 ? "" : ",",
               type, (unsigned)status, (unsigned)(client != IO_OBJECT_NULL));
        if (client && IOServiceClose(client) != KERN_SUCCESS) {
            IOObjectRelease(service);
            return 5;
        }
    }
    puts("]}");
    IOObjectRelease(service);
    return 0;
}
