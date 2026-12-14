#include "Catalog.h"
#include "BootOwner.hpp"
#include "Pipe.hpp"
#include "DisplayOutput.hpp"
#include "MetalNode.h"
#include "Window.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSerialize.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/IOLocks.h>
#include <sys/proc.h>
#include <mach/mach_time.h>

// 一次发布对应一份记录。只有持有管理连接的进程能读取，卸载与读取不共享裸设备指针。
class JKCatalogHistory final : public OSObject {
    OSDeclareDefaultStructors(JKCatalogHistory)
    IOLock *lock = nullptr;
    IOLock *colorLock = nullptr;
    bool passthrough = true;
    bool metalOpened = false;
    JKBootOwner launch;
    JKDisplayOutput *output = nullptr;
    JKAccessSnapshot data{};
    JKAccessSnapshot *frozen = nullptr;
    struct SurfaceId {
        UInt32 pid, id;
    } surfaces[128]{};
    task_t pipeOwner = nullptr;
    UInt32 pipeCount = 0;

public:
    bool prepare(UInt32 mode) {
        if (!OSObject::init())
            return false;
        data.version = JK_ACCESS_VERSION;
        data.mode = mode;
        frozen = IONewZero(JKAccessSnapshot, 1);
        if (!frozen)
            return false;
        lock = IOLockAlloc();
        colorLock = IOLockAlloc();
        return lock && colorLock;
    }
    void bind(UInt64 entry) {
        IOLockLock(lock);
        data.entry = entry;
        IOLockUnlock(lock);
    }
    bool controlMode() const { return data.mode == JK_CONTROL_METAL; }
    IOReturn armOutput() {
        if (!controlMode() && data.mode != JK_REMATCH_METAL)
            return kIOReturnUnsupported;
        auto *state = IONewZero(JKDisplayOutput, 1);
        if (!state)
            return kIOReturnNoMemory;
        IOLockLock(lock);
        const bool allowed = !output && data.entry;
        if (allowed)
            output = state;
        IOLockUnlock(lock);
        if (!allowed)
            IODelete(state, JKDisplayOutput, 1);
        return allowed ? kIOReturnSuccess : kIOReturnBusy;
    }
    bool wantsOutput(task_t owner) {
        IOLockLock(lock);
        const bool enabled = output && pipeCount && pipeOwner == owner;
        IOLockUnlock(lock);
        return enabled;
    }
    void flushed(task_t owner, UInt32 pid, UInt32 width, UInt32 height, UInt32 stride) {
        IOLockLock(lock);
        if (output && pipeCount && pipeOwner == owner)
            output->flushed(pid, width, height, stride);
        IOLockUnlock(lock);
    }
    void colorCommitted(task_t owner, UInt32 pid, UInt32 tx, const OSData *table) {
        UInt32 generation = 0, checksum = 0;
        IOLockLock(lock);
        if (output && pipeCount && pipeOwner == owner &&
            output->commit(data.entry, pid, tx, table ? table->getBytesNoCopy() : nullptr,
                           table ? table->getLength() : 0)) {
            generation = output->header.generation;
            checksum = output->header.checksum;
        }
        IOLockUnlock(lock);
        if (generation)
            record(pid, JK_ACCESS_OUTPUT_COMMIT, generation, checksum);
    }
    OSData *copyOutput() {
        IOLockLock(lock);
        auto *value = output && pipeCount && output->size()
            ? OSData::withBytes(output, output->size()) : nullptr;
        const auto generation = value ? output->header.generation : 0;
        const auto hash = value ? output->header.checksum : 0;
        IOLockUnlock(lock);
        if (value)
            record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_OUTPUT_READ, generation, hash);
        return value;
    }
    bool setBootOwner(UInt64 uid) {
        IOLockLock(lock);
        const bool ok = controlMode() && launch.assign(uid);
        IOLockUnlock(lock);
        return ok;
    }
    bool claimWindow(UInt32 uid) {
        IOLockLock(lock);
        const bool ok = launch.open(uid);
        IOLockUnlock(lock);
        return ok;
    }
    bool bootInfo(UInt32 uid) {
        IOLockLock(lock);
        const bool ok = launch.info(uid);
        IOLockUnlock(lock);
        return ok;
    }
    void retireBoot() {
        IOLockLock(lock);
        launch.retire();
        IOLockUnlock(lock);
    }
    bool hasMetalClient() {
        IOLockLock(lock);
        const bool found = metalOpened;
        IOLockUnlock(lock);
        return found;
    }
    void free() override {
        if (output)
            IODelete(output, JKDisplayOutput, 1);
        if (frozen)
            IODelete(frozen, JKAccessSnapshot, 1);
        if (colorLock)
            IOLockFree(colorLock);
        if (lock)
            IOLockFree(lock);
        OSObject::free();
    }
    void begin(UInt32 type) {
        IOLockLock(lock);
        ++data.pending;
        if (type == 4 && data.pipes != UINT32_MAX)
            ++data.pipes;
        IOLockUnlock(lock);
    }
    // 同一次发布的所有管线共享校正状态。仅当已有管线为直通且整个输入表和输出表都线性时省略编程。
    IOReturn setColor(IOFramebuffer *fb, JKPostGamma &table, bool &unchanged) {
        IOLockLock(colorLock);
        unchanged = table.unchanged(passthrough);
        IOReturn status = kIOReturnSuccess;
        if (!unchanged) {
            status = fb->setGammaTable(3, JKPostGamma::samples, 16, table.values);
            if (status == kIOReturnSuccess)
                passthrough = table.identity && table.sourceLinear;
        }
        IOLockUnlock(colorLock);
        return status;
    }
    void record(UInt32 pid, UInt32 kind, UInt32 key, UInt32 result) {
        IOLockLock(lock);
        if (kind == JK_ACCESS_CLIENT && key == JK_METAL_DEVICE_TYPE && !result)
            metalOpened = true;
        if (kind == JK_ACCESS_CLIENT)
            --data.pending;
        if (data.events != UINT32_MAX) {
            ++data.events;
            UInt32 i = 0;
            for (; i < data.used; ++i) {
                const auto &r = data.rows[i];
                if (r.pid == pid && r.kind == kind && r.key == key && r.result == result)
                    break;
            }
            if (i == JK_ACCESS_LIMIT)
                ++data.dropped;
            else if (i == data.used)
                data.rows[data.used++] = {pid, kind, key, result, data.events, 1};
            else
                ++data.rows[i].count;
        } else {
            data.dropped = UINT32_MAX;
        }
        IOLockUnlock(lock);
    }
    bool attachPipe(task_t owner) {
        IOLockLock(lock);
        const bool available = owner && (!pipeOwner || pipeOwner == owner) && pipeCount < UINT32_MAX;
        if (available) {
            pipeOwner = owner;
            ++pipeCount;
        }
        IOLockUnlock(lock);
        return available;
    }
    void detachPipe(task_t owner) {
        IOLockLock(lock);
        if (owner == pipeOwner && pipeCount && !--pipeCount) {
            pipeOwner = nullptr;
            if (output)
                output->reset();
        }
        IOLockUnlock(lock);
    }
    bool hasPipe(task_t owner) {
        IOLockLock(lock);
        const bool match = pipeCount && owner && pipeOwner == owner;
        IOLockUnlock(lock);
        return match;
    }
    IOReturn assignSurface(UInt32 pid, UInt32 old, UInt32 id) {
        IOLockLock(lock);
        SurfaceId *found = nullptr, *empty = nullptr, *conflict = nullptr;
        for (auto &item : surfaces) {
            if (!item.id)
                empty = &item;
            else if (item.pid == pid) {
                if (item.id == old)
                    found = &item;
                else if (item.id == id)
                    conflict = &item;
            }
        }
        IOReturn status = kIOReturnSuccess;
        if (conflict)
            status = kIOReturnExclusiveAccess;
        else if (old && !found)
            status = kIOReturnNotFound;
        else if (!found && !empty)
            status = kIOReturnNoResources;
        else
            *(found ? found : empty) = id ? SurfaceId{pid, id} : SurfaceId{};
        IOLockUnlock(lock);
        return status;
    }
    IOReturn snapshot(UInt32 page, void *dest) {
        static_assert(JK_ACCESS_PAGE_BYTES == 3112);
        if (page >= JK_ACCESS_PAGES)
            return kIOReturnBadArgument;
        IOLockLock(lock);
        // 读首页时一次性固定所有行。后续页只读取本次快照，期间图形进程仍可更新统计。
        if (!page)
            memcpy(frozen, &data, sizeof(data));
        const auto start = page * JK_ACCESS_PAGE;
        if (page && start >= frozen->used) {
            IOLockUnlock(lock);
            return kIOReturnNotReady;
        }
        memcpy(dest, frozen, JK_ACCESS_HEADER_BYTES);
        memcpy(static_cast<UInt8 *>(dest) + JK_ACCESS_HEADER_BYTES, frozen->rows + start,
               JK_ACCESS_PAGE * sizeof(JKAccessRecord));
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    }
};

#include "DeviceControl.hpp"
#include "BootChannel.hpp"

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
    IOService *pipeFB = nullptr;
    OSString *pipePath = nullptr;
    bool surfaceMode = false;
    template<class Client>
    IOReturn openDisplayClient(task_t owner, void *security, UInt32 type, OSDictionary *properties,
                      IOUserClient **handler);
    JKCatalogHistory *history = nullptr;
    void noteKey(const char *key, bool found) const;
public:
    bool configure(UInt32 type, JKCatalogHistory *log, IOService *endpoint);
    bool bindPipe(IOService *fb, OSString *path);
    bool setPipeCapabilities(bool enabled);
    using IOAccelerator::copyProperty;
    OSObject *copyProperty(const OSSymbol *key) const override;
    OSObject *copyProperty(const OSString *key) const override;
    OSObject *copyProperty(const char *key) const override;
    bool start(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owner, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

class JKPublicationClient final : public IOUserClient {
    OSDeclareDefaultStructors(JKPublicationClient)
    IOLock *activation = nullptr;
    bool staged = false;
    bool transactions = false;
    IOReturn activate();
    IOReturn enableTransactions();
    JKVgpuPublished *device = nullptr;
    JKVgpuDeviceControl *control = nullptr;
    JKCatalogHistory *history = nullptr;
    IOService *display = nullptr;
    OSString *path = nullptr;
    OSNumber *index = nullptr;
    bool selectDisplay();
    bool linkDisplay(bool withPipe);
    void unlinkDisplay();
public:
    bool start(IOService *provider) override;
    bool publish(IOService *bridge, UInt32 type);
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override;
};

OSDefineMetaClassAndStructors(JKCatalogHistory, OSObject)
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

static bool stagedMode(UInt32 type) {
    return type == JK_STAGE_METAL || type == JK_REMATCH_METAL || type == JK_CONTROL_METAL;
}

static bool pciMode(UInt32 type) {
    return type == JK_PUBLISH_PCI_DISPLAY || type == JK_PUBLISH_PCI_METAL ||
           type == JK_PUBLISH_PIPE || type == JK_PUBLISH_SURFACES || stagedMode(type);
}

static bool pciValue(IOService *device, const char *name, UInt32 expected) {
    auto *value = device->copyProperty(name);
    const auto *data = OSDynamicCast(OSData, value);
    UInt32 word = 0;
    if (data && data->getLength() == sizeof(word))
        memcpy(&word, data->getBytesNoCopy(), sizeof(word));
    OSSafeReleaseNULL(value);
    return word == expected;
}

// 只使用当前显示器已经绑定的 PCI 父节点，不打开 PCI 设备或更改 VMwareGfx 的资源。
static IOService *copyDisplayPCI(IOService *framebuffer) {
    auto *graphics = framebuffer->copyParentEntry(gIOServicePlane);
    if (!graphics)
        return nullptr;
    auto *parent = graphics->metaCast("VMwareGfx") ? graphics->copyParentEntry(gIOServicePlane) : nullptr;
    graphics->release();
    auto *pci = OSDynamicCast(IOService, parent);
    if (!pci || pci->isInactive() || !pci->metaCast("IOPCIDevice") ||
        !pciValue(pci, "vendor-id", 0x15ad) || !pciValue(pci, "device-id", 0x0405) ||
        !pciValue(pci, "class-code", 0x030000)) {
        OSSafeReleaseNULL(parent);
        return nullptr;
    }
    auto *children = pci->getChildIterator(gIOServicePlane);
    bool available = children != nullptr;
    if (children) {
        while (auto *child = children->getNextObject())
            if (child->metaCast("IOAccelerator") || child->metaCast("AppleGraphicsDeviceControl"))
                available = false;
        available &= children->isValid();
        children->release();
    }
    if (!available)
        OSSafeReleaseNULL(pci);
    return pci;
}

bool JKVgpuCatalog::start(IOService *provider) {
    IOLog("JKVgpuCatalog start enter\n");
    if (!provider || !provider->metaCast(JK_SERVICE) || !number(provider, JK_ABI_KEY, JK_ABI) ||
        !number(provider, JK_SIZE_KEY, JK_WINDOW_SIZE) || !IOService::start(provider))
        return false;
    if (!setProperty(JK_ABI_KEY, JK_ABI, 32) || !setProperty(JK_SIZE_KEY, JK_WINDOW_SIZE, 32))
        return false;
    // 启动时只注册控制服务。没有持有者时不创建图形节点。
    IOLog("JKVgpuCatalog registering\n");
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
        type != JK_PUBLISH_DISPLAY && type != JK_PUBLISH_METAL_DISPLAY && !pciMode(type))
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
    activation = IOLockAlloc();
    return activation && IOUserClient::start(provider) && provider->open(this);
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
bool JKPublicationClient::selectDisplay() {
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
    return display && !display->isInactive() && !display->getProperty("IOAccelTypes") &&
           !display->getProperty("IOAccelIndex");
}

bool JKPublicationClient::linkDisplay(bool withPipe) {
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
           (!withPipe || device->bindPipe(display, path)) &&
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
    auto *endpoint = findBackend(bridge);
    if (!endpoint)
        return false;
    const bool link = pciMode(type) || type == JK_PUBLISH_DISPLAY || type == JK_PUBLISH_METAL_DISPLAY;
    if (link && !selectDisplay()) {
        unlinkDisplay();
        endpoint->release();
        return false;
    }
    IOService *pci = pciMode(type) ? copyDisplayPCI(display) : nullptr;
    IOService *parent = pciMode(type) ? pci : endpoint;
    auto *child = new JKVgpuPublished;
    history = new JKCatalogHistory;
    if (parent && child && history && child->init() && history->prepare(type) &&
        child->configure(type, history, endpoint) && child->attach(parent)) {
        if (child->start(parent)) {
            device = child;
            // IORegistry 在首次附加后才分配编号。
            history->bind(child->getRegistryEntryID());
            staged = stagedMode(type);
            if (link && !linkDisplay(type == JK_PUBLISH_PIPE || type == JK_PUBLISH_SURFACES || staged)) {
                child->terminate();
                device = nullptr;
            } else if (type == JK_CONTROL_METAL) {
                IOLog("JKVgpuDeviceControl publish enter\n");
                control = JKVgpuDeviceControl::publish(pci, display, history, child->getRegistryEntryID());
                IOLog("JKVgpuDeviceControl publish result=%u\n", unsigned(control != nullptr));
                if (control)
                    device->registerService();
                else {
                    child->terminate();
                    device = nullptr;
                }
            } else if (type != JK_ATTACH_ONLY && type != JK_STAGE_METAL) {
                device->registerService();
            }
        } else {
            child->detach(parent);
        }
    }
    OSSafeReleaseNULL(pci);
    endpoint->release();
    if (!device) {
        unlinkDisplay();
        OSSafeReleaseNULL(child);
    }
    return device != nullptr;
}

IOReturn JKPublicationClient::activate() {
    // 仅由持有本次发布的管理连接执行。先装入两个插件属性，再让 IOKit 匹配该节点。
    IOLockLock(activation);
    if (!staged || isInactive()) {
        IOLockUnlock(activation);
        return kIOReturnNotReady;
    }
    auto *target = device;
    if (!target || target->isInactive() || !display ||
        display->isInactive() || display->getProperty("IOAccelTypes") != path ||
        display->getProperty("IOAccelIndex") != index) {
        IOLockUnlock(activation);
        return kIOReturnNotReady;
    }
    if (!target->setProperty("MetalPluginClassName", JK_PLUGIN_CLASS) ||
        !target->setProperty("MetalPluginName", JK_PLUGIN_NAME)) {
        target->removeProperty("MetalPluginClassName");
        IOLockUnlock(activation);
        return kIOReturnNoMemory;
    }
    staged = false;
    target->retain();
    IOLockUnlock(activation);
    target->registerService();
    const auto status = target->isInactive() ? kIOReturnNotAttached : kIOReturnSuccess;
    target->release();
    return status;
}

IOReturn JKPublicationClient::enableTransactions() {
    IOLockLock(activation);
    IOReturn status = kIOReturnNotReady;
    if (control && !staged && !isInactive() && device && !device->isInactive() &&
        display && !display->isInactive() && display->getProperty("IOAccelTypes") == path &&
        display->getProperty("IOAccelIndex") == index && history->hasMetalClient()) {
        if (transactions)
            status = kIOReturnBusy;
        else if (device->setPipeCapabilities(true)) {
            transactions = true;
            history->retireBoot();
            status = kIOReturnSuccess;
        } else
            status = kIOReturnNoMemory;
    }
    IOLockUnlock(activation);
    history->record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_PIPE_ENABLE, 1,
                    static_cast<UInt32>(status));
    return status;
}

IOReturn JKPublicationClient::clientClose() {
    if (!isInactive())
        terminate();
    return kIOReturnSuccess;
}

void JKPublicationClient::stop(IOService *provider) {
    if (activation) {
        IOLockLock(activation);
        staged = false;
        if (history)
            history->retireBoot();
        IOLockUnlock(activation);
    }
    if (control && !control->isInactive()) {
        // 请求回收。AGDC 可拒绝在线终止，此时发布脚本会在确认归属后重启回收。
        const bool accepted = control->terminate(kIOServiceRequired);
        IOLog("JKVgpuDeviceControl retire accepted=%u inactive=%u\n",
              unsigned(accepted), unsigned(control->isInactive()));
    }
    OSSafeReleaseNULL(control);
    unlinkDisplay();
    if (device && !device->isInactive())
        device->terminate();
    OSSafeReleaseNULL(device);
    if (provider->isOpen(this))
        provider->close(this);
    IOUserClient::stop(provider);
}

void JKPublicationClient::free() {
    if (activation)
        IOLockFree(activation);
    OSSafeReleaseNULL(history);
    IOUserClient::free();
}

IOReturn JKPublicationClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                             IOExternalMethodDispatch *, OSObject *, void *) {
    if (!history || isInactive())
        return kIOReturnNotReady;
    if (selector == JK_CATALOG_OUTPUT) {
        if (!args || args->asyncWakePort || args->scalarInputCount || args->scalarOutputCount ||
            args->structureInputSize || args->structureOutputSize ||
            args->structureInputDescriptor || args->structureOutputDescriptor)
            return kIOReturnBadArgument;
        if (clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        IOLockLock(activation);
        const auto status = staged && !isInactive() ? history->armOutput() : kIOReturnNotReady;
        IOLockUnlock(activation);
        return status;
    }
    if (selector == JK_CATALOG_BOOT_OWNER) {
        if (!args || args->asyncWakePort || !args->scalarInput || args->scalarInputCount != 1 ||
            args->scalarOutputCount || args->structureInputSize || args->structureOutputSize ||
            args->structureInputDescriptor || args->structureOutputDescriptor)
            return kIOReturnBadArgument;
        if (clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        IOLockLock(activation);
        const bool ok = staged && !isInactive() && history->setBootOwner(args->scalarInput[0]);
        IOLockUnlock(activation);
        return ok ? kIOReturnSuccess : kIOReturnNotReady;
    }
    if (selector == JK_CATALOG_ACTIVATE || selector == JK_CATALOG_TRANSACTIONS) {
        if (!args || args->asyncWakePort || args->scalarInputCount || args->scalarOutputCount ||
            args->structureInputSize || args->structureOutputSize ||
            args->structureInputDescriptor || args->structureOutputDescriptor)
            return kIOReturnBadArgument;
        if (selector == JK_CATALOG_TRANSACTIONS)
            return history->controlMode() ? enableTransactions() : kIOReturnUnsupported;
        return activate();
    }
    if (selector >= JK_CATALOG_SNAPSHOT + JK_ACCESS_PAGES)
        return kIOReturnUnsupported;
    if (!args || args->asyncWakePort || args->scalarInputCount || args->scalarOutputCount ||
        args->structureInputSize || args->structureInputDescriptor || args->structureOutputDescriptor ||
        !args->structureOutput || args->structureOutputSize != JK_ACCESS_PAGE_BYTES)
        return kIOReturnBadArgument;
    return history->snapshot(selector - JK_CATALOG_SNAPSHOT, args->structureOutput);
}

bool JKVgpuPublished::configure(UInt32 type, JKCatalogHistory *log, IOService *endpoint) {
    if (!endpoint || !endpoint->metaCast(JK_METAL_SERVICE) || endpoint->isInactive() ||
        !number(endpoint, JK_ABI_KEY, JK_ABI) || !number(endpoint, JK_SIZE_KEY, JK_WINDOW_SIZE))
        return false;
    endpoint->retain();
    backend = endpoint;
    surfaceMode = type == JK_PUBLISH_SURFACES || stagedMode(type);
    log->retain();
    history = log;
    setName(JK_PUBLISHED);
    if (!setProperty("IOMatchCategory", "IOAccelerator") ||
        !setProperty("IOProviderClass", pciMode(type) ? "IOPCIDevice" : JK_METAL_SERVICE) ||
        (pciMode(type) && !setProperty(JK_METAL_BACKEND, backend->getRegistryEntryID(), 64)) ||
        !setProperty("CFBundleIdentifier", "local.jk.JKVgpuCatalog") ||
        !setProperty("JKPublicationMode", type, 32) ||
        !setProperty(JK_ABI_KEY, JK_ABI, 32) || !setProperty(JK_SIZE_KEY, JK_WINDOW_SIZE, 32))
        return false;
    return stagedMode(type) || (type != JK_PUBLISH_METAL && type != JK_PUBLISH_METAL_DISPLAY &&
            type != JK_PUBLISH_PCI_METAL && type != JK_PUBLISH_PIPE && !surfaceMode) ||
           (setProperty("MetalPluginName", JK_PLUGIN_NAME) &&
            setProperty("MetalPluginClassName", JK_PLUGIN_CLASS));
}

bool JKVgpuPublished::start(IOService *provider) {
    return provider && !provider->isInactive() && backend && !backend->isInactive() &&
           (provider == backend || provider->metaCast("IOPCIDevice")) &&
           IOAccelerator::start(provider);
}

void JKVgpuPublished::free() {
    OSSafeReleaseNULL(pipePath);
    OSSafeReleaseNULL(pipeFB);
    OSSafeReleaseNULL(history);
    OSSafeReleaseNULL(backend);
    IOAccelerator::free();
}

void JKVgpuPublished::noteKey(const char *key, bool found) const {
    if (!history || !key)
        return;
    UInt32 property = 0;
    if (!strcmp(key, "MetalPluginName"))
        property = JK_KEY_METAL;
    else if (!strcmp(key, "MetalPluginClassName"))
        property = JK_KEY_DEVICE_CLASS;
    else if (!strcmp(key, "AcceleratorProperties"))
        property = JK_KEY_ACCELERATOR_PROPERTIES;
    else if (!strcmp(key, "IOAccelIndex"))
        property = JK_KEY_ACCELERATOR_INDEX;
    else if (!strcmp(key, "IOAccelTypes"))
        property = JK_KEY_ACCELERATOR_TYPES;
    else if (!strcmp(key, "IOAccelDisplayPipeCapabilities"))
        property = JK_KEY_DISPLAY_PIPE_CAPS;
    if (property)
        history->record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_PROPERTY, property, found ? 1 : 0);
}

OSObject *JKVgpuPublished::copyProperty(const OSSymbol *key) const {
    if (history && key && key->isEqualTo(JK_OUTPUT_KEY))
        return history->copyOutput();
    auto *value = IOAccelerator::copyProperty(key);
    noteKey(key ? key->getCStringNoCopy() : nullptr, value != nullptr);
    return value;
}

OSObject *JKVgpuPublished::copyProperty(const OSString *key) const {
    if (history && key && key->isEqualTo(JK_OUTPUT_KEY))
        return history->copyOutput();
    auto *value = IOAccelerator::copyProperty(key);
    noteKey(key ? key->getCStringNoCopy() : nullptr, value != nullptr);
    return value;
}

OSObject *JKVgpuPublished::copyProperty(const char *key) const {
    if (history && key && !strcmp(key, JK_OUTPUT_KEY))
        return history->copyOutput();
    auto *value = IOAccelerator::copyProperty(key);
    noteKey(key, value != nullptr);
    return value;
}

class JKDisplayPipe final : public IOUserClient {
    OSDeclareDefaultStructors(JKDisplayPipe)
    JKCatalogHistory *history = nullptr;
    IOService *display = nullptr;
    OSString *route = nullptr;
    UInt64 accelerator = 0;
    bool permitted = false;
    IOLock *lock = nullptr;
    bool associated = false;
    task_t pipeTask = nullptr;
    JKPipeState transactions;
    OSData *stagedColor = nullptr;
    bool negotiated = false;
    OSAsyncReference64 completionRef{};
    bool registered = false;

    IOReturn subscribe(IOExternalMethodArguments *a) {
        if (!associated || !permitted || current_task() != pipeTask)
            return kIOReturnNotPrivileged;
        if (!history->controlMode() || !negotiated)
            return kIOReturnUnsupported;
        if (!a->asyncWakePort || !a->asyncReference || a->asyncReferenceCount != 3 ||
            a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize ||
            a->structureOutputDescriptor || a->structureInputDescriptor ||
            !a->structureInput || a->structureInputSize != 24)
            return kIOReturnBadArgument;
        UInt32 kind = 0;
        memcpy(&kind, static_cast<const UInt8 *>(a->structureInput) + 16, sizeof(kind));
        IOReturn result = kIOReturnUnsupported;
        if (kind == 1) {
            if (registered)
                result = kIOReturnBusy;
            else {
                memcpy(completionRef, a->asyncReference, 3 * sizeof(completionRef[0]));
                registered = true;
                result = kIOReturnSuccess;
            }
        }
        history->record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_PIPE_NOTIFY, kind,
                        static_cast<UInt32>(result));
        return result;
    }

    void unsubscribe() {
        if (!registered)
            return;
        registered = false;
        releaseAsyncReference64(completionRef);
        bzero(completionRef, sizeof(completionRef));
    }

    IOReturn completed(const JKPipeState::Description &desc, UInt32 size, UInt32 pid) {
        if (!desc.cookie)
            return kIOReturnSuccess;
        if (!registered || transactions.wait(desc.id) != JKPipeState::Status::Complete)
            return kIOReturnNotReady;
        // 仅给已完成的空事务和已处理的颜色事务回执，时间为同步操作完成时刻。
        const UInt32 count = rgfxPipeCompletionCount(size, true);
        io_user_reference_t words[kRgfxPipeCompletionWordsMax]{};
        rgfxPipeCompletionWords(words, count, desc.cookie, desc.id, mach_absolute_time());
        const auto sent = sendAsyncResult64WithOptions(completionRef, kIOReturnSuccess,
                                                       words, count, kIOUserNotifyOptionCanDrop);
        history->record(pid, JK_ACCESS_PIPE_COMPLETION, count, static_cast<UInt32>(sent));
        return sent;
    }

    static IOReturn reply(JKPipeState::Status status) {
        switch (status) {
        case JKPipeState::Status::Complete: return kIOReturnSuccess;
        case JKPipeState::Status::Invalid: return kIOReturnBadArgument;
        case JKPipeState::Status::NotReady: return kIOReturnNotReady;
        case JKPipeState::Status::ApplyGamma: return kIOReturnNotReady;
        case JKPipeState::Status::Unsupported: return kIOReturnUnsupported;
        }
    }

    IOReturn gamma(UInt32 selector, IOExternalMethodArguments *a) {
        auto *buffer = a->structureInputDescriptor;
        const auto length = buffer ? buffer->getLength() : a->structureInputSize;
        const auto pid = static_cast<UInt32>(proc_selfpid());
        history->record(pid, JK_ACCESS_GAMMA_INPUT, selector,
                        length > UINT32_MAX ? UINT32_MAX : static_cast<UInt32>(length));
        if (length < kRgfxGammaHeaderSize || length > JKPostGamma::maxInput) {
            transactions.refusedColor();
            return kIOReturnBadArgument;
        }
        const auto *input = static_cast<const UInt8 *>(a->structureInput);
        UInt8 *copy = nullptr;
        if (buffer) {
            copy = IONew(UInt8, length);
            if (!copy) {
                transactions.refusedColor();
                return kIOReturnNoMemory;
            }
            auto status = buffer->prepare(kIODirectionOut);
            if (status == kIOReturnSuccess) {
                const auto copied = buffer->readBytes(0, copy, length);
                status = buffer->complete(kIODirectionOut);
                if (copied != length)
                    status = kIOReturnError;
            }
            if (status != kIOReturnSuccess) {
                IODelete(copy, UInt8, length);
                transactions.refusedColor();
                return status;
            }
            input = copy;
        }
        const auto result = transactions.stage(input, static_cast<UInt32>(length), selector);
        if (result == JKPostGamma::Decode::Stage) {
            OSSafeReleaseNULL(stagedColor);
            if (transactions.post.unchanged(true) && transactions.post.count >= 2 &&
                transactions.post.count <= JK_OUTPUT_LIMIT && history->wantsOutput(pipeTask))
                stagedColor = OSData::withBytes(input + kRgfxGammaHeaderSize,
                                                transactions.post.count * kRgfxGammaEntrySize);
        }
        if (copy)
            IODelete(copy, UInt8, length);
        const UInt32 entries = result == JKPostGamma::Decode::Stage ? transactions.post.count : 0;
        history->record(pid, JK_ACCESS_GAMMA_DECODE, entries, static_cast<UInt32>(result));
        if (result == JKPostGamma::Decode::Stage) {
            history->record(pid, JK_ACCESS_GAMMA_ERROR, transactions.post.different,
                            transactions.post.maxError);
            history->record(pid, JK_ACCESS_GAMMA_LINEAR, transactions.post.sourceLinear,
                            transactions.post.identity);
        }
        switch (result) {
        case JKPostGamma::Decode::Invalid: return kIOReturnBadArgument;
        case JKPostGamma::Decode::Unsupported: return kIOReturnUnsupported;
        case JKPostGamma::Decode::Ignored:
        case JKPostGamma::Decode::Stage: return kIOReturnSuccess;
        }
    }

    IOReturn applyGamma(UInt32 pid) {
        auto *fb = OSDynamicCast(IOFramebuffer, display);
        auto &table = transactions.post;
        const UInt32 kind = !table.count ? 0u : table.identity ? 1u : 2u;
        IOReturn status = kIOReturnNotAttached;
        bool unchanged = false;
        if (fb && !fb->isInactive() && fb->metaCast("VMwareFramebuffer") &&
            current_task() == pipeTask && history->hasPipe(pipeTask))
            status = history->setColor(fb, table, unchanged);
        if (unchanged) {
            status = reply(transactions.unchanged());
            history->record(pid, JK_ACCESS_GAMMA_KEEP, kind, static_cast<UInt32>(status));
            return status;
        }
        history->record(pid, JK_ACCESS_GAMMA_APPLY, kind, static_cast<UInt32>(status));
        const auto done = transactions.applied(status == kIOReturnSuccess);
        return status == kIOReturnSuccess ? reply(done) : status;
    }

    IOReturn transaction(UInt32 selector, IOExternalMethodArguments *a) {
        if (!associated)
            return kIOReturnUnsupported;
        if (current_task() != pipeTask)
            return kIOReturnNotPrivileged;
        if (a->scalarInputCount || a->structureOutputDescriptor || a->structureOutputSize)
            return kIOReturnBadArgument;
        if (selector == 4) {
            if (a->scalarOutputCount != 1 || !a->scalarOutput || a->structureInputSize ||
                a->structureInputDescriptor)
                return kIOReturnBadArgument;
            OSSafeReleaseNULL(stagedColor);
            a->scalarOutput[0] = transactions.begin();
            return kIOReturnSuccess;
        }
        if (a->scalarOutputCount)
            return kIOReturnBadArgument;
        if (selector >= 5 && selector <= 7)
            return gamma(selector, a);
        if (selector != 8 && selector != 9)
            return kIOReturnUnsupported;
        auto *buffer = a->structureInputDescriptor;
        const auto length = buffer ? buffer->getLength() : a->structureInputSize;
        if (selector == 8 ? (length != kRgfxPipeTransactionBytes && length != kRgfxPipeTransactionBytesShort)
                          : length != 12)
            return kIOReturnBadArgument;
        UInt8 bytes[kRgfxPipeTransactionBytes] = {};
        if (buffer) {
            const auto status = buffer->prepare(kIODirectionOut);
            if (status != kIOReturnSuccess)
                return status;
            const auto copied = buffer->readBytes(0, bytes, length);
            const auto finished = buffer->complete(kIODirectionOut);
            if (finished != kIOReturnSuccess || copied != length)
                return kIOReturnError;
        } else if (a->structureInput) {
            memcpy(bytes, a->structureInput, length);
        } else {
            return kIOReturnBadArgument;
        }
        if (selector == 9) {
            UInt32 id;
            memcpy(&id, bytes, sizeof(id));
            return reply(transactions.wait(id));
        }
        JKPipeState::Description desc{};
        const auto status = transactions.submit(bytes, static_cast<UInt32>(length), desc, registered);
        const auto pid = static_cast<UInt32>(proc_selfpid());
        history->record(pid, JK_ACCESS_TX_FLAGS, static_cast<UInt32>(length), desc.flags);
        history->record(pid, JK_ACCESS_TX_DIRTY, static_cast<UInt32>(desc.dirty),
                        static_cast<UInt32>(desc.dirty >> 32));
        const auto result = status == JKPipeState::Status::ApplyGamma ? applyGamma(pid) : reply(status);
        if (status == JKPipeState::Status::ApplyGamma && result == kIOReturnSuccess)
            history->colorCommitted(pipeTask, pid, desc.id, stagedColor);
        return result == kIOReturnSuccess ? completed(desc, static_cast<UInt32>(length), pid) : result;
    }

    IOReturn capabilities(IOExternalMethodArguments *a) {
        if (a->scalarInputCount || a->structureInputSize || a->structureInputDescriptor ||
            a->scalarOutputCount)
            return kIOReturnBadArgument;
        auto *provider = getProvider();
        auto *property = provider ? provider->copyProperty("AcceleratorProperties") : nullptr;
        auto *props = OSDynamicCast(OSDictionary, property);
        auto *caps = props ? OSDynamicCast(OSDictionary, props->getObject("IOAccelDisplayPipeCapabilities"))
                           : nullptr;
        if (!caps) {
            OSSafeReleaseNULL(property);
            return kIOReturnNotAttached;
        }
        const bool enabled = caps->getObject("TransactionsSupported") == kOSBooleanTrue;
        auto *serialized = OSSerialize::withCapacity(512);
        const bool ok = serialized && caps->serialize(serialized);
        OSSafeReleaseNULL(property);
        if (!ok) {
            OSSafeReleaseNULL(serialized);
            return kIOReturnNoMemory;
        }
        const UInt32 bytes = serialized->getLength();
        IOReturn status = kIOReturnNoSpace;
        if (auto *buffer = a->structureOutputDescriptor) {
            if (bytes <= a->structureOutputDescriptorSize && bytes <= buffer->getLength()) {
                status = buffer->prepare(kIODirectionIn);
                if (status == kIOReturnSuccess) {
                    const auto copied = buffer->writeBytes(0, serialized->text(), bytes);
                    status = buffer->complete(kIODirectionIn);
                    if (copied != bytes)
                        status = kIOReturnError;
                    if (status == kIOReturnSuccess)
                        a->structureOutputDescriptorSize = bytes;
                }
            }
        } else if (a->structureOutput && bytes <= a->structureOutputSize) {
            memcpy(a->structureOutput, serialized->text(), bytes);
            a->structureOutputSize = bytes;
            status = kIOReturnSuccess;
        }
        serialized->release();
        if (status == kIOReturnSuccess)
            negotiated = enabled;
        return status;
    }

    IOReturn call(UInt32 selector, IOExternalMethodArguments *a) {
        if (!a || (a->asyncWakePort && selector != 3))
            return kIOReturnUnsupported;
        if (isInactive() || display->isInactive())
            return kIOReturnNotAttached;
        auto *path = display->copyProperty("IOAccelTypes");
        const bool linked = path && path == route && number(display, "IOAccelIndex", 0);
        OSSafeReleaseNULL(path);
        if (!linked)
            return kIOReturnNotAttached;
        if (selector == 2) {
            const auto status = capabilities(a);
            if (history->controlMode())
                history->record(static_cast<UInt32>(proc_selfpid()), JK_ACCESS_PIPE_CAPABILITIES,
                                negotiated, static_cast<UInt32>(status));
            return status;
        }
        if (selector == 3)
            return subscribe(a);
        if (selector >= 4 && selector <= 9)
            return transaction(selector, a);
        if (selector != 0)
            return kIOReturnUnsupported;
        if (a->scalarInputCount != 1 || !a->scalarInput || a->scalarOutputCount != 1 ||
            !a->scalarOutput || a->structureInputSize || a->structureOutputSize ||
            a->structureInputDescriptor || a->structureOutputDescriptor)
            return kIOReturnBadArgument;
        if (!permitted || current_task() != pipeTask)
            return kIOReturnNotPrivileged;
        const auto index = a->scalarInput[0];
        if (index && index != UINT32_MAX && index != UINT64_MAX)
            return kIOReturnBadArgument;
        if (!associated && !history->attachPipe(pipeTask))
            return kIOReturnExclusiveAccess;
        associated = true;
        a->scalarOutput[0] = accelerator;
        return kIOReturnSuccess;
    }

public:
    bool bind(task_t owner, JKCatalogHistory *log, IOService *fb, OSString *path, UInt64 entry) {
        lock = IOLockAlloc();
        if (!lock || !log || !fb || !path || !entry)
            return false;
        // 使用 Reims 在显示管线关联时检查的系统授权，不授予普通应用绑定权限。
        auto *grant = copyClientEntitlement(owner, "com.apple.private.hid.client.event-monitor");
        permitted = grant == kOSBooleanTrue;
        pipeTask = owner;
        OSSafeReleaseNULL(grant);
        log->retain();
        history = log;
        fb->retain();
        display = fb;
        path->retain();
        route = path;
        accelerator = entry;
        return true;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        IOLockLock(lock);
        const auto status = call(selector, args);
        const auto kind = associated ? JK_ACCESS_BOUND_PIPE : JK_ACCESS_PIPE;
        IOLockUnlock(lock);
        history->record(static_cast<UInt32>(proc_selfpid()), kind, selector,
                        static_cast<UInt32>(status));
        return status;
    }

    void stop(IOService *provider) override {
        IOLockLock(lock);
        unsubscribe();
        if (associated)
            history->detachPipe(pipeTask);
        associated = false;
        IOLockUnlock(lock);
        IOUserClient::stop(provider);
    }

    IOReturn clientClose() override {
        if (!isInactive())
            terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        unsubscribe();
        OSSafeReleaseNULL(stagedColor);
        OSSafeReleaseNULL(route);
        OSSafeReleaseNULL(display);
        OSSafeReleaseNULL(history);
        if (lock)
            IOLockFree(lock);
        IOUserClient::free();
    }
};

OSDefineMetaClassAndStructors(JKDisplayPipe, IOUserClient)

bool JKVgpuPublished::setPipeCapabilities(bool enabled) {
    auto *pipe = OSDictionary::withCapacity(2);
    auto *props = OSDictionary::withCapacity(2);
    auto *category = OSString::withCString("IOAccelerator");
    const bool ok = pipe && props && category &&
        pipe->setObject("DisplayPipeSupported", kOSBooleanTrue) &&
        pipe->setObject("TransactionsSupported", enabled ? kOSBooleanTrue : kOSBooleanFalse) &&
        props->setObject("IOAccelDisplayPipeCapabilities", pipe) &&
        props->setObject("IOMatchCategory", category) &&
        setProperty("AcceleratorProperties", props);
    OSSafeReleaseNULL(category);
    OSSafeReleaseNULL(props);
    OSSafeReleaseNULL(pipe);
    return ok;
}

bool JKVgpuPublished::bindPipe(IOService *fb, OSString *path) {
    if (!fb || !path || pipeFB || pipePath || !fb->metaCast("VMwareFramebuffer"))
        return false;
    // CoreDisplay 创建事务对象时也要求 Metal 设备，开机时两者尚未就绪。
    if (!setProperty("DisplayPortCount", 1ull, 64) || !setPipeCapabilities(false))
        return false;
    fb->retain();
    pipeFB = fb;
    path->retain();
    pipePath = path;
    return true;
}

#include "Surface.hpp"

template<class Client>
IOReturn JKVgpuPublished::openDisplayClient(task_t owner, void *security, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler) {
    if (!pipeFB || !pipePath)
        return kIOReturnUnsupported;
    if (isInactive() || pipeFB->isInactive())
        return kIOReturnNotAttached;
    auto *client = new Client;
    if (!client)
        return kIOReturnNoMemory;
    if (!client->initWithTask(owner, security, type, properties) ||
        !client->bind(owner, history, pipeFB, pipePath, getRegistryEntryID()) ||
        !client->attach(this)) {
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

IOReturn JKVgpuPublished::newUserClient(task_t owner, void *security, UInt32 type,
                                        OSDictionary *properties, IOUserClient **handler) {
    if (!handler || !owner)
        return kIOReturnBadArgument;
    *handler = nullptr;
    if (!history)
        return kIOReturnNotReady;
    history->begin(type);
    const auto pid = static_cast<UInt32>(proc_selfpid());
    IOReturn result = kIOReturnUnsupported;
    if (type == 4) {
        result = openDisplayClient<JKDisplayPipe>(owner, security, type, properties, handler);
    } else if (type == 0 && surfaceMode) {
        result = openDisplayClient<JKDisplaySurface>(owner, security, type, properties, handler);
    } else if (type == JK_BOOT_WINDOW && history->controlMode()) {
        result = openDisplayClient<JKBootWindow>(owner, security, type, properties, handler);
    } else if (type == JK_METAL_DEVICE_TYPE && current_task()==owner && history->bootInfo(kauth_getuid())) {
        result = openDisplayClient<JKBootMetalInfo>(owner, security, type, properties, handler);
    } else if (type == JK_METAL_DEVICE_TYPE) {
        result = !backend || backend->isInactive() || isInactive() ? kIOReturnNotReady :
            backend->newUserClient(owner, security, type, properties, handler);
    }
    history->record(pid, JK_ACCESS_CLIENT, type, static_cast<UInt32>(result));
    return result;
}
