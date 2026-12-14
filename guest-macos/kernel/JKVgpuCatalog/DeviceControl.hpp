#pragma once

#include <stddef.h>
#include "RgfxAgdcDisplays.hpp"

namespace jkControl {
struct Description {
    uint32_t version;
    char name[32];
    uint16_t vendor;
    uint16_t device;
    uint32_t kind;
};

static_assert(sizeof(Description) == 0x2c && __builtin_offsetof(Description, vendor) == 0x24);

// 与 copyDisplayPCI 核对的控制器一致。只报告 VMwareFramebuffer 实际提供的一个输出。
constexpr Description description = {0x10000, "JKVgpu", 0x15ad, 0x0405, 2};
constexpr uint32_t components = 3;
constexpr size_t streamBytes = 0xb0;
constexpr size_t queryBytes = 0x196c;

// 采用 Reims 的单输出布局。两组尺寸取自 VMwareFramebuffer，保留未知字段为零。
inline bool stream(void *output, size_t bytes, uint32_t width, uint32_t height) {
    if (!output || bytes != streamBytes || !width || !height)
        return false;
    uint32_t data[streamBytes / 4]{};
    data[0x08 / 4] = 1;
    data[0x1c / 4] = data[0x44 / 4] = width;
    data[0x20 / 4] = data[0x54 / 4] = height;
    data[0x84 / 4] = 1;
    __builtin_memcpy(output, data, sizeof(data));
    return true;
}

template<class T>
bool reply(void *buffer, size_t bytes, const T &value) {
    if (!buffer || bytes != sizeof(T))
        return false;
    __builtin_memcpy(buffer, &value, sizeof(T));
    return true;
}

inline bool mode(void *output, size_t bytes, uint32_t width, uint32_t height) {
    if (!output || bytes != queryBytes || !width || !height)
        return false;
    auto *data = static_cast<uint8_t *>(output);
    const uint32_t count = 1;
    __builtin_memcpy(data + 8, &count, sizeof(count));
    __builtin_memset(data + 12, 0, bytes - 12);
    // 0x711 的 0x10 请求在同一项中携带两个模式尺寸。
    const uint32_t values[] = {1, 0, height, width, height, width, 0x10000};
    for (unsigned n = 0; n < 2; ++n)
        __builtin_memcpy(data + 12 + 0x1c + n * 0x188, values, sizeof(values));
    return true;
}

inline bool pipeline(void *output, size_t bytes, uint32_t request, uint32_t width, uint32_t height) {
    if (!output || bytes != queryBytes || !request || (request & (request - 1)) ||
        !(request & 0xffbf))
        return false;
    if (request == 0x10)
        return mode(output, bytes, width, height);
    auto *p = static_cast<uint8_t *>(output);
    const uint32_t count = 1;
    __builtin_memcpy(p + 8, &count, sizeof(count));
    __builtin_memset(p + 12, 0, bytes - 12);
    // 未实现每平面的变换和颜色表，平面掩码为零。全屏颜色表由事务选择器 7 处理。
    if (request == 1) {
        const uint32_t entry[] = {5, 0, 0, 0, 8, 0, 0, 0, 0x30300, 0xbf800000, 0x3f800000};
        __builtin_memcpy(p + 12, entry, sizeof(entry));
    }
    return true;
}
}

#ifdef KERNEL
#include "AppleGraphicsDeviceControl.hpp"

class JKVgpuDeviceControl final : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(JKVgpuDeviceControl)
    JKCatalogHistory *history = nullptr;
    IOFramebuffer *display = nullptr;
    UInt32 initialWidth = 0, initialHeight = 0;

    static bool geometry(IOFramebuffer *fb, UInt32 &width, UInt32 &height) {
        IODisplayModeID mode = 0;
        IOIndex depth = 0;
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            if (!attempt && fb->getCurrentDisplayMode(&mode, &depth) != kIOReturnSuccess)
                continue;
            if (attempt == 1 && fb->getStartupDisplayMode(&mode, &depth) != kIOReturnSuccess)
                continue;
            // 首次启动当前模式可能还是 0。仅当 framebuffer 能确认模式 1 时才使用它。
            if (attempt == 2)
                mode = 1;
            IODisplayModeInformation info{};
            if (mode && fb->getInformationForDisplayMode(mode, &info) == kIOReturnSuccess &&
                info.nominalWidth && info.nominalHeight) {
                width = info.nominalWidth;
                height = info.nominalHeight;
                return true;
            }
        }
        return false;
    }

    IOReturn answer(UInt32 key, const void *input, size_t in, void *output, size_t out) {
        using namespace jkControl;
        auto *pci = getProvider();
        if (!pci || !display || pci->isInactive() || display->isInactive() || isInactive())
            return kIOReturnNotAttached;
        if (key == 1 && (!in || in == sizeof(description)))
            return reply(output, out, description) ? kIOReturnSuccess : kIOReturnUnsupported;
        if (key == 3) {
            if (!in)
                return reply(output, out, components) ? kIOReturnSuccess : kIOReturnUnsupported;
            if (in == sizeof(UInt32) && !out) {
                UInt32 flags;
                memcpy(&flags, input, sizeof(flags));
                return setProperty("JKInitFlags", flags, 32) ? kIOReturnSuccess : kIOReturnNoMemory;
            }
        }
        if (key == 0x980 && out == sizeof(RgfxAgdcDisplays)) {
            // 仅向 AGDC 库传递由本服务持有的对象，用户态的注册表编号由库转换。
            const uint64_t fb = reinterpret_cast<uintptr_t>(display);
            const auto table = rgfxAgdcDisplays(1, reinterpret_cast<uintptr_t>(pci), &fb);
            return reply(output, out, table) ? kIOReturnSuccess : kIOReturnUnsupported;
        }
        if (key == 0x921 && (!in || in == streamBytes) && out == streamBytes) {
            UInt32 width = initialWidth, height = initialHeight;
            geometry(display, width, height);
            history->record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_DISPLAY_GEOMETRY,
                            width, height);
            return stream(output, out, width, height) ? kIOReturnSuccess : kIOReturnNotReady;
        }
        if (key == 0x925 && in == 12 && out == 12) {
            UInt32 port;
            memcpy(&port, input, sizeof(port));
            if (rgfxAgdcDisplay(port, kRgfxAgdcNamedFromOne, 1) != 0)
                return kIOReturnBadArgument;
            uintptr_t connected = 0;
            const auto status = display->getAttributeForConnection(0, kConnectionCheckEnable, &connected);
            if (status != kIOReturnSuccess)
                return status;
            const UInt32 active = connected ? 1 : 0;
            memcpy(static_cast<UInt8 *>(output) + 8, &active, sizeof(active));
            return kIOReturnSuccess;
        }
        if (key == 0x711 && in == queryBytes && out == in) {
            UInt32 header[2];
            memcpy(header, input, sizeof(header));
            if (rgfxAgdcDisplay(header[0], kRgfxAgdcNamedFromZero, 1) != 0)
                return kIOReturnBadArgument;
            UInt32 width = initialWidth, height = initialHeight;
            if (header[1] == 0x10)
                geometry(display, width, height);
            const auto status = pipeline(output, out, header[1], width, height)
                ? kIOReturnSuccess : kIOReturnUnsupported;
            history->record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_DISPLAY_QUERY,
                            header[1], static_cast<UInt32>(status));
            return status;
        }
        if (key == 0x986 && in == 0x90 && out == in) {
            UInt32 head[3];
            memcpy(head, input, sizeof(head));
            if (rgfxAgdcDisplay(head[0], kRgfxAgdcNamedFromOne, 1) != 0 || head[2] >= 0xff)
                return kIOReturnBadArgument;
            UInt8 block[128]{};
            IOByteCount size = sizeof(block);
            const auto status = display->getDDCBlock(0, head[2] + 1, kIODDCBlockTypeEDID,
                                                     0, block, &size);
            if (status != kIOReturnSuccess)
                return status;
            if (size != sizeof(block))
                return kIOReturnError;
            memcpy(static_cast<UInt8 *>(output) + 12, block, sizeof(block));
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

public:
    static JKVgpuDeviceControl *publish(IOService *pci, IOService *fb, JKCatalogHistory *log, UInt64 entry) {
        auto *display = OSDynamicCast(IOFramebuffer, fb);
        if (!pci || !display || !log || !display->metaCast("VMwareFramebuffer"))
            return nullptr;
        auto *control = new JKVgpuDeviceControl;
        if (!control)
            return nullptr;
        if (control->init() && geometry(display, control->initialWidth, control->initialHeight) &&
            control->setProperty("IOMatchCategory", "JKVgpuDeviceControl") &&
            control->setProperty("IOProviderClass", "IOPCIDevice") &&
            control->setProperty("CFBundleIdentifier", "local.jk.JKVgpuCatalog") &&
            control->setProperty("JKFramebufferID", display->getRegistryEntryID(), 64) &&
            control->setProperty("JKAcceleratorID", entry, 64)) {
            control->setName("JKVgpuDeviceControl");
            display->retain();
            control->display = display;
            log->retain();
            control->history = log;
            if (control->attach(pci)) {
                if (control->start(pci))
                    return control;
                control->detach(pci);
            }
        }
        control->release();
        return nullptr;
    }

    using AppleGraphicsDeviceControl::vendor_doDeviceAttribute;
    IOReturn vendor_doDeviceAttribute(UInt32 key, uintptr_t *input, size_t in, uintptr_t *output,
                                      size_t *size, IOExternalMethodArguments *) override {
        const auto out = output && size ? *size : 0;
        const auto status = answer(key, input, input ? in : 0, output, out);
        if (history) {
            history->record(static_cast<UInt32>(proc_selfpid()),
                            out ? JK_ACCESS_CONTROL_READ : JK_ACCESS_CONTROL_WRITE,
                            key, static_cast<UInt32>(status));
            if (key == 0x980 || key == 0x711 || key == 0x921 || status == kIOReturnUnsupported) {
                const UInt32 inputSize = !input ? 0 : in < 0xffff ? static_cast<UInt32>(in) : 0xffff;
                const UInt32 outputSize = out < 0xffff ? static_cast<UInt32>(out) : 0xffff;
                history->record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_CONTROL_SIZE,
                                key, (inputSize << 16) | outputSize);
            }
        }
        return status;
    }

    void free() override {
        OSSafeReleaseNULL(display);
        OSSafeReleaseNULL(history);
        AppleGraphicsDeviceControl::free();
    }
};
OSDefineMetaClassAndStructors(JKVgpuDeviceControl, AppleGraphicsDeviceControl)
#endif
