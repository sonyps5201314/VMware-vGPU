#include "Catalog.h"
#include "MetalNode.h"
#include "Window.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>

class JKVgpuCatalog final : public IOService {
    OSDeclareDefaultStructors(JKVgpuCatalog)
public:
    bool start(IOService *provider) override;
    IOReturn newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

class JKVgpuPublished final : public IOAccelerator {
    OSDeclareDefaultStructors(JKVgpuPublished)
    IOService *backend = nullptr;
public:
    bool configure(UInt32 type);
    bool start(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

class JKPublicationClient final : public IOUserClient {
    OSDeclareDefaultStructors(JKPublicationClient)
    JKVgpuPublished *device = nullptr;
    IOService *display = nullptr;
    OSString *path = nullptr;
    OSNumber *index = nullptr;
    bool linkDisplay();
    void unlinkDisplay();
public:
    bool start(IOService *provider) override;
    bool publish(IOService *bridge, UInt32 type);
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(JKVgpuCatalog, IOService)
OSDefineMetaClassAndStructors(JKVgpuPublished, IOAccelerator)
OSDefineMetaClassAndStructors(JKPublicationClient, IOUserClient)

static bool number(IOService *service, const char *key, UInt32 value) {
    auto *property = service->copyProperty(key);
    const auto *n = OSDynamicCast(OSNumber, property);
    const bool ok = n && n->unsigned64BitValue() == value;
    OSSafeReleaseNULL(property);
    return ok;
}

bool JKVgpuCatalog::start(IOService *provider) {
    if (!provider || !provider->metaCast(JK_SERVICE) || !number(provider, JK_ABI_KEY, JK_ABI) ||
        !number(provider, JK_SIZE_KEY, JK_WINDOW_SIZE) || !IOService::start(provider))
        return false;
    if (!setProperty(JK_ABI_KEY, JK_ABI, 32) || !setProperty(JK_SIZE_KEY, JK_WINDOW_SIZE, 32))
        return false;
    // 启动时只注册控制服务。没有持有者时不创建图形节点。
    registerService();
    IOLog("JKVgpuCatalog ABI 1 ready\n");
    return true;
}

IOReturn JKVgpuCatalog::newUserClient(task_t owner, void *security, UInt32 type,
                                      OSDictionary *properties, IOUserClient **handler) {
    if (!handler || !owner)
        return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != JK_ATTACH_ONLY && type != JK_PUBLISH_IOKIT && type != JK_PUBLISH_METAL &&
        type != JK_PUBLISH_DISPLAY && type != JK_PUBLISH_METAL_DISPLAY)
        return kIOReturnUnsupported;
    if (IOUserClient::clientHasPrivilege(owner, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    auto *bridge = getProvider();
    if (isInactive() || !bridge || bridge->isInactive())
        return kIOReturnNotReady;
    auto *client = new JKPublicationClient;
    if (!client)
        return kIOReturnNoMemory;
    if (!client->initWithTask(owner, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnNotReady;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnExclusiveAccess;
    }
    if (!client->publish(bridge, type)) {
        client->terminate();
        client->release();
        return kIOReturnNotReady;
    }
    *handler = client;
    return kIOReturnSuccess;
}

bool JKPublicationClient::start(IOService *provider) {
    return IOUserClient::start(provider) && provider->open(this);
}

static IOService *findBackend(IOService *bridge) {
    auto *iter = bridge->getChildIterator(gIOServicePlane);
    if (!iter)
        return nullptr;
    IOService *found = nullptr;
    while (auto *object = iter->getNextObject()) {
        auto *child = OSDynamicCast(IOService, object);
        if (child && child->metaCast(JK_METAL_SERVICE) && !child->isInactive()) {
            if (found) {
                OSSafeReleaseNULL(found);
                break;
            }
            child->retain();
            found = child;
        }
    }
    if (!iter->isValid())
        OSSafeReleaseNULL(found);
    iter->release();
    return found;
}

// 只关联唯一且尚无加速器的 VMware 显示器。不改显示模式、显存或已有的路由。
bool JKPublicationClient::linkDisplay() {
    auto *match = IOService::serviceMatching("IOFramebuffer");
    if (!match)
        return false;
    auto *iter = IOService::getMatchingServices(match);
    match->release();
    if (!iter)
        return false;
    auto *fb = OSDynamicCast(IOService, iter->getNextObject());
    if (fb && fb->metaCast("VMwareFramebuffer") && !iter->getNextObject() && iter->isValid()) {
        fb->retain();
        display = fb;
    }
    iter->release();
    if (!display || display->isInactive() || display->getProperty("IOAccelTypes") ||
        display->getProperty("IOAccelIndex"))
        return false;
    char location[512] = {};
    int length = sizeof(location);
    if (!device->getPath(location, &length, gIOServicePlane) || length <= 0 ||
        length >= static_cast<int>(sizeof(location)))
        return false;
    auto *resolved = IORegistryEntry::fromPath(location);
    const bool same = resolved == device;
    OSSafeReleaseNULL(resolved);
    if (!same)
        return false;
    path = OSString::withCString(location);
    index = OSNumber::withNumber(0ull, 32);
    return path && index && device->setProperty("IOAccelIndex", index) &&
           display->setProperty("IOAccelIndex", index) && display->setProperty("IOAccelTypes", path);
}

void JKPublicationClient::unlinkDisplay() {
    if (!display)
        return;
    // 只撤回本次发布写入的对象，保留其他驱动随后设置的值。
    if (path && display->getProperty("IOAccelTypes") == path)
        display->removeProperty("IOAccelTypes");
    if (index && display->getProperty("IOAccelIndex") == index)
        display->removeProperty("IOAccelIndex");
    OSSafeReleaseNULL(path);
    OSSafeReleaseNULL(index);
    OSSafeReleaseNULL(display);
}

bool JKPublicationClient::publish(IOService *bridge, UInt32 type) {
    IOService *parent = findBackend(bridge);
    if (!parent)
        return false;
    auto *child = new JKVgpuPublished;
    if (child && child->init() && child->configure(type) && child->attach(parent)) {
        if (child->start(parent)) {
            device = child;
            if ((type == JK_PUBLISH_DISPLAY || type == JK_PUBLISH_METAL_DISPLAY) && !linkDisplay()) {
                unlinkDisplay();
                child->terminate();
                OSSafeReleaseNULL(device);
                parent->release();
                return false;
            }
            if (type != JK_ATTACH_ONLY)
                device->registerService();
        } else {
            child->detach(parent);
        }
    }
    parent->release();
    if (!device)
        OSSafeReleaseNULL(child);
    return device != nullptr;
}

IOReturn JKPublicationClient::clientClose() {
    if (!isInactive())
        terminate();
    return kIOReturnSuccess;
}

void JKPublicationClient::stop(IOService *provider) {
    unlinkDisplay();
    if (device && !device->isInactive())
        device->terminate();
    OSSafeReleaseNULL(device);
    if (provider->isOpen(this))
        provider->close(this);
    IOUserClient::stop(provider);
}

bool JKVgpuPublished::configure(UInt32 type) {
    setName(JK_PUBLISHED);
    if (!setProperty("IOMatchCategory", "IOAccelerator") ||
        !setProperty("IOProviderClass", JK_METAL_SERVICE) ||
        !setProperty("CFBundleIdentifier", "local.jk.JKVgpuCatalog") ||
        !setProperty("JKPublicationMode", type, 32) ||
        !setProperty(JK_ABI_KEY, JK_ABI, 32) || !setProperty(JK_SIZE_KEY, JK_WINDOW_SIZE, 32))
        return false;
    return (type != JK_PUBLISH_METAL && type != JK_PUBLISH_METAL_DISPLAY) ||
           (setProperty("MetalPluginName", JK_PLUGIN_NAME) &&
            setProperty("MetalPluginClassName", JK_PLUGIN_CLASS));
}

bool JKVgpuPublished::start(IOService *provider) {
    if (!provider || !provider->metaCast(JK_METAL_SERVICE) || provider->isInactive() ||
        !number(provider, JK_ABI_KEY, JK_ABI) || !number(provider, JK_SIZE_KEY, JK_WINDOW_SIZE) ||
        !IOAccelerator::start(provider))
        return false;
    provider->retain();
    backend = provider;
    return true;
}

void JKVgpuPublished::free() {
    OSSafeReleaseNULL(backend);
    IOAccelerator::free();
}

IOReturn JKVgpuPublished::newUserClient(task_t owner, void *security, UInt32 type,
                                        OSDictionary *properties, IOUserClient **handler) {
    if (!handler || !owner)
        return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != JK_METAL_DEVICE_TYPE)
        return kIOReturnUnsupported;
    if (!backend || backend->isInactive() || isInactive())
        return kIOReturnNotReady;
    return backend->newUserClient(owner, security, type, properties, handler);
}
