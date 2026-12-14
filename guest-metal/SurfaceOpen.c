#include "Catalog.h"
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOAccelSurfaceConnect.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static kern_return_t shape(io_connect_t client, uint8_t *memory, size_t bytes) {
    IOAccelDeviceRegion r = {0};
    r.bounds.w = 127;
    r.bounds.h = 53;
    const uint64_t args[] = {0, 0, (uintptr_t)memory, 512, bytes};
    return IOConnectCallMethod(client, kIOAccelSurfaceSetShapeBackingAndLength, args, 5,
                               &r, sizeof(r), NULL, NULL, NULL, NULL);
}

static kern_return_t obtain(io_connect_t client, int writeAccess, IOAccelSurfaceInformation *info) {
    const uint64_t options = 0;
    size_t size = sizeof(*info);
    const uint32_t selector = writeAccess ? kIOAccelSurfaceWriteLockOptions : kIOAccelSurfaceReadLockOptions;
    kern_return_t status = IOConnectCallMethod(client, selector, &options, 1, NULL, 0,
                                               NULL, NULL, info, &size);
    if (!status && size != sizeof(*info))
        return kIOReturnUnderrun;
    return status;
}

static kern_return_t unlock(io_connect_t client, int writeAccess) {
    const uint64_t options = 0;
    const uint32_t selector = writeAccess ? kIOAccelSurfaceWriteUnlockOptions : kIOAccelSurfaceReadUnlockOptions;
    return IOConnectCallScalarMethod(client, selector, &options, 1, NULL, NULL);
}

static int valid(IOAccelSurfaceInformation *info, uint8_t *memory) {
    return info->address[0] == (uintptr_t)memory && info->rowBytes == 512 && info->width == 127 &&
           info->height == 53 && info->pixelFormat == kIOAccelSurfaceModeColorDepthBGRA32;
}

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    char *end = NULL;
    uint64_t id = strtoull(argv[1], &end, 10);
    if (!id || *end)
        return 2;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(id));
    if (!svc || !IOObjectConformsTo(svc, JK_PUBLISHED))
        return 3;
    io_connect_t first = 0, second = 0;
    if (IOServiceOpen(svc, mach_task_self(), 0, &first) ||
        IOServiceOpen(svc, mach_task_self(), 0, &second))
        return 4;
    uint8_t memory[512 * 53];
    memset(memory, 0xa5, sizeof(memory));
    IOAccelSurfaceInformation info = {0};
    const uint64_t args[] = {0x4a4b, kIOAccelSurfaceModeColorDepthBGRA32};
    if (IOConnectCallScalarMethod(first, kIOAccelSurfaceSetIDMode, args, 2, NULL, NULL) ||
        IOConnectCallScalarMethod(second, kIOAccelSurfaceSetIDMode, args, 2, NULL, NULL) != kIOReturnExclusiveAccess)
        return 5;
    if (shape(first, memory, sizeof(memory)-1) != kIOReturnBadArgument ||
        obtain(first, 1, &info) != kIOReturnNotReady ||
        shape(first, memory, sizeof(memory)) || obtain(first, 1, &info) || !valid(&info, memory))
        return 6;
    uint8_t *p = (uint8_t *)(uintptr_t)info.address[0];
    for (unsigned y = 0; y < 53; ++y)
        for (unsigned x = 0; x < 508; ++x)
            p[y*512+x] = (uint8_t)(x + y*37);
    if (obtain(first, 0, &info) != kIOReturnBusy ||
        shape(first, memory, sizeof(memory)) != kIOReturnBusy ||
        unlock(first, 0) != kIOReturnNotReady || unlock(first, 1) ||
        obtain(first, 0, &info) || !valid(&info, memory))
        return 7;
    p = (uint8_t *)(uintptr_t)info.address[0];
    for (unsigned y = 0; y < 53; ++y)
        for (unsigned x = 0; x < 512; ++x)
            if (p[y*512+x] != (x < 508 ? (uint8_t)(x + y*37) : 0xa5))
                return 8;
    const uint64_t flush[] = {0, 0};
    if (unlock(first, 0) ||
        IOConnectCallScalarMethod(first, kIOAccelSurfaceFlush, flush, 2, NULL, NULL) != kIOReturnUnsupported ||
        shape(first, NULL, 0) != KERN_SUCCESS ||
        obtain(first, 0, &info) != kIOReturnNotPermitted || IOServiceClose(first))
        return 9;
    kern_return_t result = kIOReturnExclusiveAccess;
    for (unsigned i = 0; i < 100 && result == kIOReturnExclusiveAccess; ++i) {
        usleep(10000);
        result = IOConnectCallScalarMethod(second, kIOAccelSurfaceSetIDMode, args, 2, NULL, NULL);
    }
    if (result || IOServiceClose(second))
        return 10;
    IOObjectRelease(svc);
    printf("{\"entry\":%llu,\"pid\":%d,\"pixels\":6731,\"bytes\":27136,\"padding\":212,\"reuse\":true}\n", id, getpid());
    return 0;
}
