#include "Window.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

class JKVgpuBridge final : public IOService {
    OSDeclareDefaultStructors(JKVgpuBridge)
public:
    bool start(IOService *provider) override;
    IOReturn newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

class JKVgpuClient final : public IOUserClient {
    OSDeclareDefaultStructors(JKVgpuClient)
    IOBufferMemoryDescriptor *window = nullptr;
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
};

OSDefineMetaClassAndStructors(JKVgpuBridge, IOService)
OSDefineMetaClassAndStructors(JKVgpuClient, IOUserClient)

bool JKVgpuBridge::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    if (!setProperty(JK_ABI_KEY, JK_ABI, 32) || !setProperty(JK_SIZE_KEY, JK_WINDOW_SIZE, 32))
        return false;
    registerService();
    IOLog("JKVgpuBridge ABI 1 ready\n");
    return true;
}

IOReturn JKVgpuBridge::newUserClient(task_t owner, void *security, UInt32 type,
                                     OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != JK_CONNECTION) return kIOReturnUnsupported;
    if (!owner || isInactive()) return kIOReturnNotReady;
    if (IOUserClient::clientHasPrivilege(owner, kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
        IOUserClient::clientHasPrivilege(owner, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    auto *client = new JKVgpuClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owner, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnNotReady;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnExclusiveAccess;
    }
    *handler = client;
    return kIOReturnSuccess;
}

bool JKVgpuClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider) || !provider->open(this)) return false;
    // 每次连接单独分配并清零。内核不解释客户端写入的命令或地址。
    window = IOBufferMemoryDescriptor::withOptions(kIOMemoryKernelUserShared | kIODirectionInOut,
                                                   JK_WINDOW_SIZE, 4096);
    if (!window || !window->getBytesNoCopy()) {
        provider->close(this);
        return false;
    }
    bzero(window->getBytesNoCopy(), JK_WINDOW_SIZE);
    return true;
}

IOReturn JKVgpuClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                          IOMemoryDescriptor **memory)
{
    if (!options || !memory) return kIOReturnBadArgument;
    *memory = nullptr;
    *options = 0;
    if (type != JK_WINDOW) return kIOReturnUnsupported;
    if (isInactive() || !window) return kIOReturnNotReady;
    window->retain();
    *memory = window;
    return kIOReturnSuccess;
}

IOReturn JKVgpuClient::clientClose()
{
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void JKVgpuClient::stop(IOService *provider)
{
    if (provider->isOpen(this)) provider->close(this);
    IOUserClient::stop(provider);
}

void JKVgpuClient::free()
{
    OSSafeReleaseNULL(window);
    IOUserClient::free();
}
