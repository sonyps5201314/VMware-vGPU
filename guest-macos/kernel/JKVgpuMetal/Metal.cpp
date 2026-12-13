#include "Accelerator.h"
#include "MetalNode.h"
#include "Query.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>

class JKVgpuMetal final : public IOAccelerator {
    OSDeclareDefaultStructors(JKVgpuMetal)
    IOService *bridge = nullptr;

public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

class JKMetalInfoClient final : public IOUserClient {
    OSDeclareDefaultStructors(JKMetalInfoClient)

public:
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
};

OSDefineMetaClassAndStructors(JKVgpuMetal, IOAccelerator)
OSDefineMetaClassAndStructors(JKMetalInfoClient, IOUserClient)

static bool matches(IOService *provider, const char *name, uint32_t expected) {
    OSObject *value = provider->copyProperty(name);
    const auto *number = OSDynamicCast(OSNumber, value);
    const bool ok = number && number->unsigned64BitValue() == expected;
    OSSafeReleaseNULL(value);
    return ok;
}

bool JKVgpuMetal::start(IOService *provider) {
    if (!provider || !provider->metaCast(JK_SERVICE) ||
        !matches(provider, JK_ABI_KEY, JK_ABI) || !matches(provider, JK_SIZE_KEY, JK_WINDOW_SIZE))
        return false;
    if (!IOAccelerator::start(provider))
        return false;
    if (!setProperty(JK_ABI_KEY, JK_ABI, 32) || !setProperty(JK_SIZE_KEY, JK_WINDOW_SIZE, 32))
        return false;
    provider->retain();
    bridge = provider;
    // 在独立进程验证 IOGPU 基类，不提前向系统显示服务发布插件。
    IOLog("JKVgpuMetal ABI 1 attached\n");
    return true;
}

void JKVgpuMetal::free() {
    OSSafeReleaseNULL(bridge);
    IOAccelerator::free();
}

IOReturn JKVgpuMetal::newUserClient(task_t owner, void *security, UInt32 type,
                                    OSDictionary *properties, IOUserClient **handler) {
    if (!handler)
        return kIOReturnBadArgument;
    *handler = nullptr;
    if (!owner || !bridge || isInactive() || bridge->isInactive())
        return kIOReturnNotReady;
    if (type == JK_ACCEL_CONNECTION)
        return bridge->newUserClient(owner, security, JK_CONNECTION, properties, handler);
    if (type != JK_METAL_DEVICE_TYPE)
        return kIOReturnUnsupported;
    if (IOUserClient::clientHasPrivilege(owner, kIOClientPrivilegeLocalUser) != kIOReturnSuccess &&
        IOUserClient::clientHasPrivilege(owner, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    auto *client = new JKMetalInfoClient;
    if (!client)
        return kIOReturnNoMemory;
    if (!client->initWithTask(owner, security, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnNotReady;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnNotReady;
    }
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn JKMetalInfoClient::clientClose() {
    if (!isInactive())
        terminate();
    return kIOReturnSuccess;
}

IOReturn JKMetalInfoClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                          IOExternalMethodDispatch *, OSObject *, void *) {
    if (isInactive())
        return kIOReturnNotReady;
    if (!args || args->structureInputDescriptor || args->asyncWakePort)
        return kIOReturnBadArgument;
    jk::DeviceReply reply;
    if (!reply.build(selector, args->scalarInputCount, args->scalarOutputCount,
                     args->structureInputSize, args->structureOutputSize))
        return kIOReturnUnsupported;
    if (args->structureOutput && !args->structureOutputDescriptor) {
        memcpy(args->structureOutput, reply.bytes, reply.length);
    } else if (!args->structureOutput && args->structureOutputDescriptor) {
        auto *memory = args->structureOutputDescriptor;
        if (memory->getLength() != reply.length)
            return kIOReturnBadArgument;
        IOReturn status = memory->prepare(kIODirectionIn);
        if (status != kIOReturnSuccess)
            return status;
        const auto n = memory->writeBytes(0, reply.bytes, reply.length);
        status = memory->complete(kIODirectionIn);
        if (status != kIOReturnSuccess)
            return status;
        if (n != reply.length)
            return kIOReturnError;
    } else {
        return kIOReturnBadArgument;
    }
    args->structureOutputSize = reply.length;
    return kIOReturnSuccess;
}
