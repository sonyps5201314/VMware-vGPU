#pragma once

#include <IOKit/graphics/IOAccelSurfaceConnect.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <kern/task.h>
#include "RgfxSurfacePlace.hpp"

// 允许客户自己的缓冲区或已绑定显示管线的同一任务原有的映射。驱动不读写其中的像素。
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
    IOMemoryMap *reference = nullptr;
    bool pendingFlush = false;
    UInt32 screenWidth = 0, screenHeight = 0, screenStride = 0;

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
        pendingFlush = false;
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
            bounds = r->bounds;
            address = length = 0;
            stride = 0;
            return kIOReturnSuccess;
        }
        if (pitch > UINT32_MAX || pitch < static_cast<UInt64>(r->bounds.w) * 4 ||
            size / pitch < static_cast<UInt64>(r->bounds.h) || size > UINT64_MAX - base)
            return kIOReturnBadArgument;
        bounds = r->bounds;
        address = base;
        pendingFlush = false;
        length = size;
        stride = static_cast<UInt32>(pitch);
        return kIOReturnSuccess;
    }

    IOReturn existingView(IOAccelSurfaceInformation &info, UInt32 &stage) {
        stage = 1;
        if (!history->hasPipe(task))
            return kIOReturnNotPermitted;
        stage = 2;
        auto *fb = OSDynamicCast(IOFramebuffer, display);
        IODisplayModeID mode = 0;
        IOIndex depthIndex = 0;
        IOPixelInformation pixels{};
        if (!fb || fb->getCurrentDisplayMode(&mode, &depthIndex) != kIOReturnSuccess ||
            fb->getPixelInformation(mode, depthIndex, kIOFBSystemAperture, &pixels) != kIOReturnSuccess ||
            pixels.bitsPerPixel != 32)
            return kIOReturnNotReady;
        stage = 3;
        UInt64 offset = 0;
        if (!rgfxSurfaceInScanout(bounds.x, bounds.y, bounds.w, bounds.h, pixels.activeWidth,
                                  pixels.activeHeight, pixels.bytesPerRow, &offset))
            return kIOReturnBadArgument;
        const UInt64 span = static_cast<UInt64>(pixels.activeHeight) * pixels.bytesPerRow;
        stage = 4;
        IODeviceMemory *range = fb->getApertureRange(kIOFBSystemAperture);
        if (!range || range->getLength() < span) {
            OSSafeReleaseNULL(range);
            return kIOReturnNotReady;
        }
        stage = 5;
        // 只能借用该任务已经拥有的同一范围，绝不回退到创建新映射。
        auto *map = range->createMappingInTask(task, 0, kIOMapAnywhere | kIOMapReference, 0, span);
        range->release();
        if (!map)
            return kIOReturnNotReady;
        stage = 6;
        IODisplayModeID checkMode = 0;
        IOIndex checkDepth = 0;
        const UInt64 base = map->getAddress();
        if (!base || map->getAddressTask() != task || map->getLength() < span ||
            (map->getMapOptions() & kIOMapReadOnly) || base > UINT64_MAX - span ||
            fb->getCurrentDisplayMode(&checkMode, &checkDepth) != kIOReturnSuccess ||
            checkMode != mode || checkDepth != depthIndex || !history->hasPipe(task)) {
            map->release();
            return kIOReturnNotReady;
        }
        reference = map;
        screenWidth = pixels.activeWidth;
        screenHeight = pixels.activeHeight;
        screenStride = pixels.bytesPerRow;
        info.address[0] = base + offset;
        info.rowBytes = pixels.bytesPerRow;
        return kIOReturnSuccess;
    }

    IOReturn acquire(IOExternalMethodArguments *a, UInt32 mode) {
        if (!id || bounds.w <= 0 || bounds.h <= 0)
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
        if (!address) {
            UInt32 stage = 0;
            const auto status = existingView(info, stage);
            history->record(pid, JK_ACCESS_SCANOUT, stage, static_cast<UInt32>(status));
            if (status != kIOReturnSuccess)
                return status;
        }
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
        if (selector == kIOAccelSurfaceFlush) {
            if (a->scalarInputCount != 2 || a->structureOutputSize)
                return kIOReturnBadArgument;
            if (address || !history->hasPipe(task))
                return kIOReturnUnsupported;
            if (held || !pendingFlush)
                return kIOReturnNotReady;
            // 像素已经写入调用者原有的扫描输出映射，只需保证存储顺序。此处不产生 GPU 完成事件。
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            pendingFlush = false;
            history->flushed(task, pid, screenWidth, screenHeight, screenStride);
            return kIOReturnSuccess;
        }
        if (a->scalarInputCount != 1 || a->structureInputSize)
            return kIOReturnUnsupported;
        if (selector == kIOAccelSurfaceReadLockOptions || selector == kIOAccelSurfaceWriteLockOptions)
            return acquire(a, selector == kIOAccelSurfaceReadLockOptions ? 1u : 2u);
        if ((selector == kIOAccelSurfaceReadUnlockOptions || selector == kIOAccelSurfaceWriteUnlockOptions)
            && !a->structureOutputSize) {
            if (held != (selector == kIOAccelSurfaceReadUnlockOptions ? 1u : 2u))
                return kIOReturnNotReady;
            if (held == 2 && reference) {
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                pendingFlush = true;
            }
            held = 0;
            OSSafeReleaseNULL(reference);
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
        pendingFlush = false;
        address = 0;
        OSSafeReleaseNULL(reference);
        IOLockUnlock(lock);
        IOUserClient::stop(provider);
    }

    IOReturn clientClose() override {
        if (!isInactive())
            terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        OSSafeReleaseNULL(reference);
        OSSafeReleaseNULL(display);
        OSSafeReleaseNULL(route);
        OSSafeReleaseNULL(history);
        if (lock)
            IOLockFree(lock);
        IOUserClient::free();
    }
};

OSDefineMetaClassAndStructors(JKDisplaySurface, IOUserClient)
