#pragma once

#include <IOKit/graphics/IOAccelSurfaceConnect.h>
#include <kern/task.h>

// 只登记调用任务自己提供的四字节像素表面。既不访问该地址，也不映射 VMware 的显示内存。
class JKDisplaySurface final : public IOUserClient {
    OSDeclareDefaultStructors(JKDisplaySurface)
    JKCatalogHistory *history = nullptr;
    IOService *display = nullptr;
    OSString *route = nullptr;
    task_t task = nullptr;
    IOLock *lock = nullptr;
    UInt32 pid = 0, id = 0, depth = 0, stride = 0;
    UInt64 address = 0, length = 0;
    IOAccelBounds bounds{};
    UInt32 held = 0;

    IOReturn setMode(const UInt64 *args) {
        if (!args[0] || args[0] > UINT32_MAX || args[1] > UINT32_MAX)
            return kIOReturnBadArgument;
        if (held)
            return kIOReturnBusy;
        const auto pixel = static_cast<UInt32>(args[1]) & kIOAccelSurfaceModeColorDepthBits;
        history->record(pid, JK_ACCESS_SURFACE_MODE, pixel, 0);
        if (pixel != kIOAccelSurfaceModeColorDepth8888 && pixel != kIOAccelSurfaceModeColorDepthBGRA32)
            return kIOReturnUnsupported;
        const auto next = static_cast<UInt32>(args[0]);
        const auto result = history->assignSurface(pid, id, next);
        if (result != kIOReturnSuccess)
            return result;
        id = next;
        depth = pixel;
        bounds = {};
        address = length = 0;
        stride = 0;
        return kIOReturnSuccess;
    }

    IOReturn shape(IOExternalMethodArguments *a, bool backing) {
        if (!id)
            return kIOReturnNotReady;
        if (held)
            return kIOReturnBusy;
        if (a->scalarInputCount != (backing ? 5u : 2u) || !a->structureInput ||
            a->structureInputSize < sizeof(IOAccelDeviceRegion) || a->structureOutputSize)
            return kIOReturnBadArgument;
        const auto *r = static_cast<const IOAccelDeviceRegion *>(a->structureInput);
        if (r->num_rects > (a->structureInputSize - sizeof(*r)) / sizeof(IOAccelBounds) ||
            r->bounds.w <= 0 || r->bounds.h <= 0)
            return kIOReturnBadArgument;
        const auto *args = a->scalarInput;
        const UInt64 base = backing ? args[2] : address;
        const UInt64 pitch = backing ? args[3] : stride;
        const UInt64 size = backing ? args[4] : length;
        history->record(pid, JK_ACCESS_SURFACE_SHAPE, backing ? 1u : 0u, base ? 1u : 0u);
        if (args[1] != 0)
            return kIOReturnUnsupported;
        if (!base) {
            bounds = {};
            address = length = 0;
            stride = 0;
            return kIOReturnUnsupported;
        }
        if (pitch > UINT32_MAX || pitch < static_cast<UInt64>(r->bounds.w) * 4 ||
            size / pitch < static_cast<UInt64>(r->bounds.h) || size > UINT64_MAX - base)
            return kIOReturnBadArgument;
        bounds = r->bounds;
        address = base;
        length = size;
        stride = static_cast<UInt32>(pitch);
        return kIOReturnSuccess;
    }

    IOReturn acquire(IOExternalMethodArguments *a, UInt32 mode) {
        if (!address)
            return kIOReturnNotReady;
        if (held)
            return kIOReturnBusy;
        if (!a->structureOutput || a->structureOutputSize != sizeof(IOAccelSurfaceInformation))
            return kIOReturnBadArgument;
        IOAccelSurfaceInformation info{};
        info.width = static_cast<UInt32>(bounds.w);
        info.height = static_cast<UInt32>(bounds.h);
        info.pixelFormat = depth;
        info.address[0] = address;
        info.rowBytes = stride;
        memcpy(a->structureOutput, &info, sizeof(info));
        held = mode;
        return kIOReturnSuccess;
    }

    IOReturn call(UInt32 selector, IOExternalMethodArguments *a) {
        if (isInactive() || display->isInactive())
            return kIOReturnNotAttached;
        if (!a || !a->scalarInput || a->scalarOutputCount || a->structureInputDescriptor ||
            a->structureOutputDescriptor || a->asyncWakePort)
            return kIOReturnUnsupported;
        auto *path = display->copyProperty("IOAccelTypes");
        const bool linked = path && path == route;
        OSSafeReleaseNULL(path);
        if (!linked)
            return kIOReturnNotAttached;
        if (selector == kIOAccelSurfaceSetIDMode && a->scalarInputCount == 2 &&
            !a->structureInputSize && !a->structureOutputSize)
            return setMode(a->scalarInput);
        if (selector == kIOAccelSurfaceSetShape || selector == kIOAccelSurfaceSetShapeBackingAndLength)
            return shape(a, selector == kIOAccelSurfaceSetShapeBackingAndLength);
        if (a->scalarInputCount != 1 || a->structureInputSize)
            return kIOReturnUnsupported;
        if (selector == kIOAccelSurfaceReadLockOptions || selector == kIOAccelSurfaceWriteLockOptions)
            return acquire(a, selector == kIOAccelSurfaceReadLockOptions ? 1u : 2u);
        if ((selector == kIOAccelSurfaceReadUnlockOptions || selector == kIOAccelSurfaceWriteUnlockOptions)
            && !a->structureOutputSize) {
            if (held != (selector == kIOAccelSurfaceReadUnlockOptions ? 1u : 2u))
                return kIOReturnNotReady;
            held = 0;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

public:
    bool bind(task_t owner, JKCatalogHistory *log, IOService *fb, OSString *path, UInt64) {
        lock = IOLockAlloc();
        if (!lock || !owner || !log || !fb || !path)
            return false;
        task = owner;
        pid = static_cast<UInt32>(proc_selfpid());
        log->retain();
        history = log;
        fb->retain();
        display = fb;
        path->retain();
        route = path;
        return true;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (current_task() != task || static_cast<UInt32>(proc_selfpid()) != pid)
            return kIOReturnNotPermitted;
        IOLockLock(lock);
        const auto status = call(selector, args);
        IOLockUnlock(lock);
        history->record(pid, JK_ACCESS_SURFACE, selector, static_cast<UInt32>(status));
        return status;
    }

    void stop(IOService *provider) override {
        IOLockLock(lock);
        if (id)
            history->assignSurface(pid, id, 0);
        id = held = 0;
        address = 0;
        IOLockUnlock(lock);
        IOUserClient::stop(provider);
    }

    IOReturn clientClose() override {
        if (!isInactive())
            terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        OSSafeReleaseNULL(display);
        OSSafeReleaseNULL(route);
        OSSafeReleaseNULL(history);
        if (lock)
            IOLockFree(lock);
        IOUserClient::free();
    }
};

OSDefineMetaClassAndStructors(JKDisplaySurface, IOUserClient)
