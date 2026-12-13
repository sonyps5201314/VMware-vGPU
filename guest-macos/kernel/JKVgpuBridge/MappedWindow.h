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

class WindowMapping {
    io_connect_t handle = IO_OBJECT_NULL;
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
public:
    WindowMapping() = default;
    WindowMapping(const WindowMapping &) = delete;
    WindowMapping &operator=(const WindowMapping &) = delete;
    ~WindowMapping() { close(); }

    bool open(io_service_t service, uint32_t type) {
        if (handle || !service || !property(service, CFSTR(JK_ABI_KEY), JK_ABI) ||
            !property(service, CFSTR(JK_SIZE_KEY), JK_WINDOW_SIZE))
            return false;
        auto rc = IOServiceOpen(service, mach_task_self(), type, &handle);
        if (rc != KERN_SUCCESS) {
            std::fprintf(stderr, "IOServiceOpen 0x%x\n", rc);
            return false;
        }
        rc = IOConnectMapMemory64(handle, JK_WINDOW, mach_task_self(), &addr, &len, kIOMapAnywhere);
        if (rc != KERN_SUCCESS || !addr || len != JK_WINDOW_SIZE) {
            std::fprintf(stderr, "IOConnectMapMemory64 0x%x\n", rc);
            close();
            return false;
        }
        return true;
    }

    uint8_t *data() const { return reinterpret_cast<uint8_t *>(addr); }

    bool close() {
        bool ok = true;
        if (addr)
            ok = IOConnectUnmapMemory64(handle, JK_WINDOW, mach_task_self(), addr) == KERN_SUCCESS;
        if (handle)
            ok = IOServiceClose(handle) == KERN_SUCCESS && ok;
        addr = len = 0;
        handle = IO_OBJECT_NULL;
        return ok;
    }
};

template <class Work> int mappedWindow(Work work) {
    auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_SERVICE));
    if (!service) {
        std::fprintf(stderr, "JKVgpuBridge 未注册\n");
        return 3;
    }
    WindowMapping window;
    const bool opened = window.open(service, JK_CONNECTION);
    IOObjectRelease(service);
    const bool ok = opened && work(window.data());
    if (!window.close() || !ok)
        return 4;
    std::fprintf(stderr, "IOKit ABI=%d bytes=%d\n", JK_ABI, JK_WINDOW_SIZE);
    return 0;
}
}
