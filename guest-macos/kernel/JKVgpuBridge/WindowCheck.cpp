#include "Window.h"
#include "reims_graphics_wire.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <array>
#include <cstdio>
#include <cstring>

static_assert(JK_SUBMIT + RGFX_RING_HEADER_SIZE + 32768 <= JK_COMPLETE);
static_assert(JK_COMPLETE + RGFX_RING_HEADER_SIZE + 16384 <= JK_UPLOAD);
static_assert(JK_UPLOAD + 65536 <= JK_DOWNLOAD);
static_assert(JK_DOWNLOAD + 65536 <= JK_WINDOW_SIZE);

bool exerciseGPU(uint8_t *window, const char *mode);

namespace {
bool layout(uint8_t *p) {
    for (size_t i = 0; i < JK_WINDOW_SIZE; ++i)
        if (p[i])
            return false;
    RgfxCommandBuffer cmd{};
    cmd.header.type = RGFX_CMD_COMMAND_BUFFER;
    cmd.header.size = sizeof(cmd);
    cmd.header.seqno = 1;
    cmd.queue_obj_id = (2ULL << RGFX_CONTEXT_OBJ_ID_SHIFT) + 1;
    cmd.cb_obj_id = cmd.queue_obj_id + 1;
    const auto offset = JK_SUBMIT + RGFX_RING_HEADER_SIZE;
    std::memcpy(p + offset, &cmd, sizeof(cmd));
    std::memset(p + JK_UPLOAD, 0x41, 65536);
    std::memset(p + JK_DOWNLOAD, 0xb2, 65536);
    RgfxCbComplete done{};
    done.header.type = RGFX_EVT_CB_COMPLETE;
    done.header.size = sizeof(done);
    done.header.seqno = cmd.header.seqno;
    done.cb_obj_id = cmd.cb_obj_id;
    std::memcpy(p + JK_COMPLETE + RGFX_RING_HEADER_SIZE, &done, sizeof(done));
    if (std::memcmp(p + offset, &cmd, sizeof(cmd)) ||
        std::memcmp(p + JK_COMPLETE + RGFX_RING_HEADER_SIZE, &done, sizeof(done)))
        return false;
    for (size_t i = 0; i < 65536; ++i)
        if (p[JK_UPLOAD + i] != 0x41 || p[JK_DOWNLOAD + i] != 0xb2)
            return false;
    return true;
}

bool property(io_service_t service, CFStringRef key, int expected) {
    CFTypeRef val = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (!val)
        return false;
    int n = 0;
    bool match = CFGetTypeID(val) == CFNumberGetTypeID() &&
                 CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberIntType, &n) && n == expected;
    CFRelease(val);
    return match;
}

bool connect(io_service_t service, bool gpu) {
    io_connect_t handle = IO_OBJECT_NULL;
    kern_return_t rc = IOServiceOpen(service, mach_task_self(), JK_CONNECTION, &handle);
    if (rc != KERN_SUCCESS) {
        std::fprintf(stderr, "IOServiceOpen 0x%x\n", rc);
        return false;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    rc = IOConnectMapMemory64(handle, JK_WINDOW, mach_task_self(), &addr, &len, kIOMapAnywhere);
    bool ok = rc == KERN_SUCCESS && len == JK_WINDOW_SIZE && layout(reinterpret_cast<uint8_t *>(addr));
    if (ok && gpu)
        ok = exerciseGPU(reinterpret_cast<uint8_t *>(addr), "iokit");
    if (rc == KERN_SUCCESS)
        ok = IOConnectUnmapMemory64(handle, JK_WINDOW, mach_task_self(), addr) == KERN_SUCCESS && ok;
    else
        std::fprintf(stderr, "IOConnectMapMemory64 0x%x\n", rc);
    return IOServiceClose(handle) == KERN_SUCCESS && ok;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--ram-control")) {
        std::array<uint8_t, JK_WINDOW_SIZE> image{};
        return layout(image.data()) && exerciseGPU(image.data(), "ram") ? 0 : 5;
    }
    if (argc == 2 && !std::strcmp(argv[1], "--layout")) {
        std::array<uint8_t, JK_WINDOW_SIZE> image{};
        if (!layout(image.data()))
            return 1;
        std::printf("layout ABI=%d bytes=%d\n", JK_ABI, JK_WINDOW_SIZE);
        return 0;
    }
    const bool gpu = argc == 2 && !std::strcmp(argv[1], "--gpu");
    if (argc != 1 && !gpu)
        return 2;
    auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_SERVICE));
    if (!service) {
        std::fprintf(stderr, "JKVgpuBridge 未注册\n");
        return 3;
    }
    const bool ok = property(service, CFSTR(JK_ABI_KEY), JK_ABI) &&
                    property(service, CFSTR(JK_SIZE_KEY), JK_WINDOW_SIZE) && connect(service, gpu);
    IOObjectRelease(service);
    if (!ok)
        return 4;
    std::fprintf(stderr, "IOKit ABI=%d bytes=%d\n", JK_ABI, JK_WINDOW_SIZE);
    return 0;
}
