#pragma once
#include <stdint.h>

#include "BootOwner.hpp"

#ifdef KERNEL
#include "Query.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <sys/kauth.h>

// 映射仅属于 GPU 服务本身，每次发布最多分配一个。信息客户端拿不到这个对象。
class JKBootWindow final : public IOUserClient {
    OSDeclareDefaultStructors(JKBootWindow)
    IOBufferMemoryDescriptor *window = nullptr;
    JKCatalogHistory *session = nullptr;
    task_t windowOwner = nullptr;
    uid_t windowUid = 0;

public:
    bool bind(task_t owner, JKCatalogHistory *log, IOService *, OSString *, UInt64) {
        const auto uid = kauth_getuid();
        if (!log || current_task() != owner || !log->claimWindow(uid))
            return false;
        windowOwner = owner;
        windowUid = uid;
        log->retain();
        session=log;
        window=IOBufferMemoryDescriptor::withOptions(kIOMemoryKernelUserShared | kIODirectionInOut,
                                                      JK_WINDOW_SIZE,4096);
        if (!window || !window->getBytesNoCopy())
            return false;
        bzero(window->getBytesNoCopy(), JK_WINDOW_SIZE);
        return true;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (!options || !memory)
            return kIOReturnBadArgument;
        *memory=nullptr;
        *options=0;
        if (type!=JK_WINDOW)
            return kIOReturnUnsupported;
        if (isInactive() || !window || !session)
            return kIOReturnNotReady;
        // IOKit 解除映射也要再次取得同一描述符。停止接受新连接不应截断原进程的清理。
        if (current_task() != windowOwner || kauth_getuid() != windowUid)
            return kIOReturnNotPrivileged;
        session->record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_BOOT_MEMORY,
                        session->bootInfo(windowUid) ? 0u : 1u, 0);
        window->retain();
        *memory=window;
        return kIOReturnSuccess;
    }

    IOReturn clientClose() override {
        if (!isInactive())
            terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        if (session)
            session->retireBoot();
        OSSafeReleaseNULL(window);
        OSSafeReleaseNULL(session);
        IOUserClient::free();
    }
};

class JKBootMetalInfo final : public IOUserClient {
    OSDeclareDefaultStructors(JKBootMetalInfo)
    task_t task = nullptr;
public:
    bool bind(task_t owner, JKCatalogHistory *log, IOService *, OSString *, UInt64) {
        if (!log || current_task()!=owner || !log->bootInfo(kauth_getuid()))
            return false;
        task=owner;
        return true;
    }
    IOReturn clientClose() override {
        if (!isInactive())
            terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                             IOExternalMethodDispatch *, OSObject *, void *) override {
        if (isInactive() || current_task()!=task)
            return kIOReturnNotAttached;
        if (!args || args->structureInputDescriptor || args->asyncWakePort)
            return kIOReturnBadArgument;
        jk::DeviceReply reply;
        if (!reply.build(selector,args->scalarInputCount,args->scalarOutputCount,
                         args->structureInputSize,args->structureOutputSize))
            return kIOReturnUnsupported;
        if (args->structureOutput && !args->structureOutputDescriptor)
            memcpy(args->structureOutput,reply.bytes,reply.length);
        else if (!args->structureOutput && args->structureOutputDescriptor) {
            auto *memory=args->structureOutputDescriptor;
            if (memory->getLength()!=reply.length)
                return kIOReturnBadArgument;
            auto status=memory->prepare(kIODirectionIn);
            if (status!=kIOReturnSuccess)
                return status;
            const auto n=memory->writeBytes(0,reply.bytes,reply.length);
            status=memory->complete(kIODirectionIn);
            if (status!=kIOReturnSuccess || n!=reply.length)
                return kIOReturnError;
        } else
            return kIOReturnBadArgument;
        args->structureOutputSize=reply.length;
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(JKBootWindow, IOUserClient)
OSDefineMetaClassAndStructors(JKBootMetalInfo, IOUserClient)
#endif
