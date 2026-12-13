#include "Accelerator.h"
#include "Window.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>

class JKVgpuAccelerator final : public IOAccelerator {
    OSDeclareDefaultStructors(JKVgpuAccelerator)
    IOService *bridge = nullptr;

public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(JKVgpuAccelerator, IOAccelerator)

static bool propertyMatches(IOService *provider, const char *name, UInt32 value) {
    OSObject *object = provider->copyProperty(name);
    const auto *number = OSDynamicCast(OSNumber, object);
    const bool match = number && number->unsigned64BitValue() == value;
    OSSafeReleaseNULL(object);
    return match;
}

bool JKVgpuAccelerator::start(IOService *provider) {
    if (!provider || !provider->metaCast(JK_SERVICE) ||
        !propertyMatches(provider, JK_ABI_KEY, JK_ABI) ||
        !propertyMatches(provider, JK_SIZE_KEY, JK_WINDOW_SIZE))
        return false;
    if (!IOAccelerator::start(provider))
        return false;
    if (!setProperty(JK_ABI_KEY, JK_ABI, 32) ||
        !setProperty(JK_SIZE_KEY, JK_WINDOW_SIZE, 32))
        return false;
    provider->retain();
    bridge = provider;
    // 在系统级插件可用前只允许从桥接服务查找子节点，避免提前向 WindowServer 发布。
    IOLog("JKVgpuAccelerator ABI 1 attached\n");
    return true;
}

IOReturn JKVgpuAccelerator::newUserClient(task_t owner, void *security, UInt32 type,
                                          OSDictionary *properties, IOUserClient **handler) {
    if (!handler)
        return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != JK_ACCEL_CONNECTION)
        return kIOReturnUnsupported;
    if (!owner || !bridge || isInactive() || bridge->isInactive())
        return kIOReturnNotReady;
    // 由原桥接服务执行权限检查、连接互斥、窗口清零和关闭。透传原调用者身份。
    return bridge->newUserClient(owner, security, JK_CONNECTION, properties, handler);
}

void JKVgpuAccelerator::free() {
    OSSafeReleaseNULL(bridge);
    IOAccelerator::free();
}
