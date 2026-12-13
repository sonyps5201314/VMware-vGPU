#pragma once

#include "Window.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <cstdio>

namespace jk {
inline bool property(io_service_t service, CFStringRef key, int expected) {
    CFTypeRef val = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (!val)
        return false;
    int n = 0;
    bool match = CFGetTypeID(val) == CFNumberGetTypeID() &&
                 CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberIntType, &n) && n == expected;
    CFRelease(val);
    return match;
}

template <class Work> int mappedWindow(Work work) {
    auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_SERVICE));
    if (!service) {
        std::fprintf(stderr, "JKVgpuBridge 未注册\n");
        return 3;
    }
    const bool abi = property(service, CFSTR(JK_ABI_KEY), JK_ABI) &&
                     property(service, CFSTR(JK_SIZE_KEY), JK_WINDOW_SIZE);
    io_connect_t handle = IO_OBJECT_NULL;
    auto rc =
        abi ? IOServiceOpen(service, mach_task_self(), JK_CONNECTION, &handle) : kIOReturnBadArgument;
    IOObjectRelease(service);
    if (rc != KERN_SUCCESS) {
        std::fprintf(stderr, "IOServiceOpen 0x%x\n", rc);
        return 4;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    rc = IOConnectMapMemory64(handle, JK_WINDOW, mach_task_self(), &addr, &len, kIOMapAnywhere);
    bool ok = false;
    if (rc == KERN_SUCCESS) {
        ok = addr && len == JK_WINDOW_SIZE && work(reinterpret_cast<uint8_t *>(addr));
        ok = IOConnectUnmapMemory64(handle, JK_WINDOW, mach_task_self(), addr) == KERN_SUCCESS && ok;
    } else {
        std::fprintf(stderr, "IOConnectMapMemory64 0x%x\n", rc);
    }
    if (IOServiceClose(handle) != KERN_SUCCESS || !ok)
        return 4;
    std::fprintf(stderr, "IOKit ABI=%d bytes=%d\n", JK_ABI, JK_WINDOW_SIZE);
    return 0;
}
}
