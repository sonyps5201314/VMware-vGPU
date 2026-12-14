#include "Catalog.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void inspectPipe(io_connect_t pipe, int capabilitiesOnly) {
    uint64_t input = 0, output = 0;
    uint32_t count = 1;
    kern_return_t bind = capabilitiesOnly ? kIOReturnUnsupported :
        IOConnectCallScalarMethod(pipe, 0, &input, 1, &output, &count);
    uint8_t buffer[1024] = {};
    size_t size = sizeof(buffer);
    kern_return_t query = IOConnectCallStructMethod(pipe, 2, NULL, 0, buffer, &size);
    int disabled = 0;
    int enabled = 0;
    int pipeSupported = 0;
    if (query == KERN_SUCCESS && size > 1 && size <= sizeof(buffer) && !buffer[size-1]) {
        CFDataRef data = CFDataCreate(NULL, buffer, (CFIndex)size-1);
        CFPropertyListRef caps = data ? CFPropertyListCreateWithData(NULL, data, 0, NULL, NULL) : NULL;
        if (caps && CFGetTypeID(caps) == CFDictionaryGetTypeID()) {
            disabled = CFDictionaryGetValue(caps, CFSTR("TransactionsSupported")) == kCFBooleanFalse;
            enabled = CFDictionaryGetValue(caps, CFSTR("TransactionsSupported")) == kCFBooleanTrue;
            pipeSupported = CFDictionaryGetValue(caps, CFSTR("DisplayPipeSupported")) == kCFBooleanTrue;
        }
        if (caps)
            CFRelease(caps);
        if (data)
            CFRelease(data);
    }
    if (capabilitiesOnly) {
        printf(",\"capabilities\":%u,\"enabled\":%d,\"disabled\":%d,\"pipe_supported\":%d",
               (unsigned)query, enabled, disabled, pipeSupported);
        return;
    }
    count = 1;
    kern_return_t begin = IOConnectCallScalarMethod(pipe, 4, NULL, 0, &output, &count);
    printf(",\"associate\":%u,\"capabilities\":%u,\"disabled\":%d,\"pipe_supported\":%d,\"begin\":%u",
           (unsigned)bind, (unsigned)query, disabled, pipeSupported, (unsigned)begin);
}

// 仅连接本次发布的项目设备，独立于 Metal 和显示枚举程序。
int main(int argc, char **argv) {
    const int capabilitiesOnly = argc == 3 && !strcmp(argv[2], "--capabilities");
    if (argc != 2 && !capabilitiesOnly)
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
    for (uint32_t type = 4; type <= (capabilitiesOnly ? 4u : 5u); ++type) {
        io_connect_t client = IO_OBJECT_NULL;
        kern_return_t status = IOServiceOpen(service, mach_task_self(), type, &client);
        printf("%s{\"type\":%u,\"result\":%u,\"handle\":%u", type == 4 ? "" : ",",
               type, (unsigned)status, (unsigned)(client != IO_OBJECT_NULL));
        if (type == 4 && client && status == KERN_SUCCESS)
            inspectPipe(client, capabilitiesOnly);
        printf("}");
        if (client && IOServiceClose(client) != KERN_SUCCESS) {
            IOObjectRelease(service);
            return 5;
        }
    }
    puts("]}");
    IOObjectRelease(service);
    return 0;
}
