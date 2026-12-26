/*
 * ReimsVmwarePci: see ReimsVmwarePci.hpp.
 */

#include "ReimsVmwarePci.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <libkern/OSByteOrder.h>
#include <mach/clock_types.h>
#include <pexpert/i386/boot.h>
#include <pexpert/pexpert.h>

#include "RgfxRegisterMailbox.hpp"

namespace {

constexpr uint16_t kVendor = 0x1234;
constexpr uint16_t kDevice = 0x5247;
constexpr uint8_t kRevision = 1;
// The device's own class, a display controller of another kind (RGFX_PCI_CLASS); the
// accelerator states an x86 Mac GPU's class on the registry (RgfxPciClass.hpp).
constexpr uint32_t kClassCode = 0x038000;
// QEMU's subsystem IDs, which the device reads as on QEMU.
constexpr uint16_t kSubsystemVendor = 0x1af4;
constexpr uint16_t kSubsystem = 0x1100;
// The device's slot on the host bridge's bus 0: one VMware's bus leaves empty (it has 0, 1, 7,
// 0xf, 0x11 and 0x15 to 0x18), and none an Intel chipset gives a meaning (2 is the integrated
// GPU, 0x1f the LPC bridge).
constexpr uint8_t kDeviceNumber = 0x10;
// The PCI host bridge the device sits under, as a GPU of the chipset's does on a Mac: Apple's
// GPU drivers walk from a GPU's IOPCIDevice up to its IOPCIBridge (AppleGPUWrangler dereferences
// the one it finds without a check, and panics where there is none).
constexpr const char *kHostBridgeClass = "AppleACPIPCI";
constexpr uint64_t kHostBridgeWaitNs = 60ull * NSEC_PER_SEC;

IOPMPowerState gPowerStates[2] = {
    {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0,
     0, 0, 0, 0, 0, 0},
};

OSData *littleEndian32(uint32_t value)
{
	const uint32_t bytes = OSSwapHostToLittleInt32(value);
	return OSData::withBytes(&bytes, sizeof(bytes));
}

bool setData(OSDictionary *table, const char *key, OSData *data)
{
	if (!data)
		return false;
	const bool set = table->setObject(key, data);
	data->release();
	return set;
}

// "0xVALUE" or "0xVALUE&0xMASK" at `p`, advancing it; false at a malformed token.
bool parseId(const char *&p, uint32_t *value, uint32_t *mask)
{
	auto hex = [&](uint32_t *out) {
		if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
			p += 2;
		uint32_t v = 0;
		int digits = 0;
		for (;; p++, digits++) {
			const char c = *p;
			uint32_t d;
			if (c >= '0' && c <= '9')
				d = static_cast<uint32_t>(c - '0');
			else if (c >= 'a' && c <= 'f')
				d = static_cast<uint32_t>(c - 'a' + 10);
			else if (c >= 'A' && c <= 'F')
				d = static_cast<uint32_t>(c - 'A' + 10);
			else
				break;
			v = (v << 4) | d;
		}
		*out = v;
		return digits > 0;
	};
	if (!hex(value))
		return false;
	*mask = 0xffffffff;
	if (*p == '&') {
		p++;
		if (!hex(mask))
			return false;
	}
	return true;
}

// Set once a host serves this boot's device (ReimsVmwareBridge::waitForHost).
uint32_t hostServedThisBoot = 0;

// The token the bridge's thread sleeps on between polls, which reimsHostKick wakes: its own, so
// that the host's interrupt on the SVGA line ends the sleep at once (ReimsVmwareBridge::serve).
// Never read or written, only its address is taken.
int hostKickEvent = 0;

} // namespace

bool hostServed()
{
	return __atomic_load_n(&hostServedThisBoot, __ATOMIC_ACQUIRE) != 0;
}

void reimsHostKick()
{
	thread_wakeup(reinterpret_cast<event_t>(&hostKickEvent));
}

// The descriptors are read where they lie in physical memory.
bool firmwareReserved(uint64_t start, uint64_t end)
{
	const boot_args *args = static_cast<const boot_args *>(PE_state.bootArgs);
	if (!args || !args->MemoryMap || args->MemoryMapDescriptorSize < sizeof(EfiMemoryRange))
		return false;
	const uint32_t count = args->MemoryMapSize / args->MemoryMapDescriptorSize;
	uint64_t at = start;
	// Each pass takes the reserved descriptor that holds `at`, until one ends at or past `end`.
	for (uint32_t pass = 0; pass <= count && at < end; pass++) {
		bool advanced = false;
		for (uint32_t i = 0; i < count && !advanced; i++) {
			const IOPhysicalAddress d = args->MemoryMap + i * args->MemoryMapDescriptorSize;
			if (IOMappedRead32(d + offsetof(EfiMemoryRange, Type)) != kEfiReservedMemoryType)
				continue;
			const uint64_t from = IOMappedRead64(d + offsetof(EfiMemoryRange, PhysicalStart));
			const uint64_t to =
			    from + IOMappedRead64(d + offsetof(EfiMemoryRange, NumberOfPages)) * PAGE_SIZE;
			if (from <= at && at < to) {
				at = to;
				advanced = true;
			}
		}
		if (!advanced)
			return false;
	}
	return at >= end;
}

namespace {

// One step of the guest's heartbeat, under the guest's magic (RgfxRegisterMailbox.hpp).
void heartbeat(volatile uint32_t *words, uint32_t *beat)
{
	words[RGFX_MAILBOX_GUEST_OFFSET / 4] = RGFX_MAILBOX_GUEST_MAGIC;
	__atomic_store_n(&words[RGFX_MAILBOX_HEARTBEAT_OFFSET / 4], ++*beat, __ATOMIC_RELEASE);
}

// Whether WindowServer has started: it opens each framebuffer with an IOFramebufferUserClient,
// which IOKit attaches under the framebuffer, and nothing before it opens one.
bool windowServerStarted()
{
	OSDictionary *matching = IOService::serviceMatching("IOFramebuffer");
	OSIterator *framebuffers = matching ? IOService::getMatchingServices(matching) : nullptr;
	OSSafeReleaseNULL(matching);
	if (!framebuffers)
		return false;
	bool open = false;
	while (!open) {
		IOService *framebuffer = OSDynamicCast(IOService, framebuffers->getNextObject());
		if (!framebuffer)
			break;
		OSIterator *children = framebuffer->getChildIterator(gIOServicePlane);
		if (!children)
			continue;
		while (OSObject *child = children->getNextObject()) {
			if (child->metaCast("IOFramebufferUserClient")) {
				open = true;
				break;
			}
		}
		children->release();
	}
	framebuffers->release();
	return open;
}

} // namespace

OSDefineMetaClassAndStructors(ReimsVmwarePciDevice, IOPCIDevice)

ReimsVmwarePciDevice *ReimsVmwarePciDevice::withBars(uint64_t bar0, uint64_t bar0Length,
                                                     uint64_t bar2, uint64_t bar2Length)
{
	OSDictionary *table = OSDictionary::withCapacity(16);
	if (!table)
		return nullptr;
	bool ok = setData(table, "vendor-id", littleEndian32(kVendor)) &&
	          setData(table, "device-id", littleEndian32(kDevice)) &&
	          setData(table, "revision-id", littleEndian32(kRevision)) &&
	          setData(table, "class-code", littleEndian32(kClassCode)) &&
	          setData(table, "subsystem-vendor-id", littleEndian32(kSubsystemVendor)) &&
	          setData(table, "subsystem-id", littleEndian32(kSubsystem));
	static const char compatible[] = "pci1af4,1100\0pci1234,5247\0pciclass,038000";
	ok = ok && setData(table, "compatible", OSData::withBytes(compatible, sizeof(compatible)));
	ok = ok && table->setObject(kRgfxMailboxProperty, kOSBooleanTrue);
	ReimsVmwarePciDevice *device = ok ? new ReimsVmwarePciNub : nullptr;
	if (device && !device->init(table))
		OSSafeReleaseNULL(device);
	table->release();
	if (!device)
		return nullptr;
	device->setName("display");
	char location[8];
	snprintf(location, sizeof(location), "%x", kDeviceNumber);
	device->setLocation(location);
	device->space.bits = 0;
	device->space.s.deviceNum = kDeviceNumber;

	IODeviceMemory *registers = IODeviceMemory::withRange(bar0, bar0Length);
	IODeviceMemory *region = IODeviceMemory::withRange(bar2, bar2Length);
	OSArray *bars = (registers && region) ? OSArray::withCapacity(2) : nullptr;
	if (bars) {
		registers->setTag(kIOPCIConfigBaseAddress0);
		region->setTag(kIOPCIConfigBaseAddress2);
		bars->setObject(registers);
		bars->setObject(region);
		device->setDeviceMemory(bars);
		bars->release();
	}
	OSSafeReleaseNULL(registers);
	OSSafeReleaseNULL(region);
	if (!bars) {
		device->release();
		return nullptr;
	}

	uint8_t *c = device->config;
	OSWriteLittleInt16(c, kIOPCIConfigVendorID, kVendor);
	OSWriteLittleInt16(c, kIOPCIConfigDeviceID, kDevice);
	c[kIOPCIConfigRevisionID] = kRevision;
	c[kIOPCIConfigClassCode] = static_cast<uint8_t>(kClassCode);
	c[kIOPCIConfigClassCode + 1] = static_cast<uint8_t>(kClassCode >> 8);
	c[kIOPCIConfigClassCode + 2] = static_cast<uint8_t>(kClassCode >> 16);
	// BAR 0: 64-bit memory; BAR 2: 64-bit prefetchable memory.
	OSWriteLittleInt32(c, kIOPCIConfigBaseAddress0, static_cast<uint32_t>(bar0) | 0x4);
	OSWriteLittleInt32(c, kIOPCIConfigBaseAddress1, static_cast<uint32_t>(bar0 >> 32));
	OSWriteLittleInt32(c, kIOPCIConfigBaseAddress2, static_cast<uint32_t>(bar2) | 0xc);
	OSWriteLittleInt32(c, kIOPCIConfigBaseAddress3, static_cast<uint32_t>(bar2 >> 32));
	OSWriteLittleInt16(c, kIOPCIConfigSubSystemVendorID, kSubsystemVendor);
	OSWriteLittleInt16(c, kIOPCIConfigSubSystemID, kSubsystem);
	return device;
}

bool ReimsVmwarePciDevice::init(OSDictionary *table)
{
	if (!IOPCIDevice::init(table))
		return false;
	lock = IOSimpleLockAlloc();
	dispatchLock = IOSimpleLockAlloc();
	return lock && dispatchLock;
}

bool ReimsVmwarePciDevice::init(IORegistryEntry *from, const IORegistryPlane *plane)
{
	return false;
}

void ReimsVmwarePciDevice::free()
{
	if (lock)
		IOSimpleLockFree(lock);
	if (dispatchLock)
		IOSimpleLockFree(dispatchLock);
	IOPCIDevice::free();
}

const OSMetaClass *ReimsVmwarePciNub::getMetaClass() const
{
	return freeing ? ReimsVmwarePciDevice::metaClass : IOPCIDevice::metaClass;
}

void ReimsVmwarePciNub::free()
{
	freeing = true;
	ReimsVmwarePciDevice::free();
}

bool ReimsVmwarePciDevice::attach(IOService *provider)
{
	if (!IOService::attach(provider))
		return false;
	PMinit();
	// IOPMrootDomain is an IOService (its only base), so it is called as one: RootDomain.h, which
	// would complete the type, does not compile in the macOS 27.2 SDK (it uses IOPMDriverAssertion
	// types the SDK no longer defines).
	reinterpret_cast<IOService *>(getPMRootDomain())->joinPMtree(this);
	registerPowerDriver(this, gPowerStates, 2);
	return true;
}

void ReimsVmwarePciDevice::detach(IOService *provider)
{
	PMstop();
	IOService::detach(provider);
}

void ReimsVmwarePciDevice::detachFromChild(IORegistryEntry *child, const IORegistryPlane *plane)
{
	IOService::detachFromChild(child, plane);
}

void ReimsVmwarePciDevice::detachAbove(const IORegistryPlane *plane)
{
	IOService::detachAbove(plane);
}

IOReturn ReimsVmwarePciDevice::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                             OSDictionary *properties, IOUserClient **client)
{
	return IOService::newUserClient(owningTask, securityID, type, properties, client);
}

bool ReimsVmwarePciDevice::handleOpen(IOService *forClient, IOOptionBits options, void *arg)
{
	return IOService::handleOpen(forClient, options, arg);
}

void ReimsVmwarePciDevice::handleClose(IOService *forClient, IOOptionBits options)
{
	IOService::handleClose(forClient, options);
}

IOReturn ReimsVmwarePciDevice::requestProbe(IOOptionBits options)
{
	return IOService::requestProbe(options);
}

IOReturn ReimsVmwarePciDevice::powerStateWillChangeTo(IOPMPowerFlags capabilities,
                                                      unsigned long stateNumber,
                                                      IOService *whatDevice)
{
	return IOPMAckImplied;
}

IOReturn ReimsVmwarePciDevice::setPowerState(unsigned long state, IOService *device)
{
	return IOPMAckImplied;
}

IOReturn ReimsVmwarePciDevice::addPowerChild(IOService *child)
{
	return IOService::addPowerChild(child);
}

IOReturn ReimsVmwarePciDevice::removePowerChild(IOPowerConnection *child)
{
	return IOService::removePowerChild(child);
}

unsigned long ReimsVmwarePciDevice::maxCapabilityForDomainState(IOPMPowerFlags domainState)
{
	return IOService::maxCapabilityForDomainState(domainState);
}

unsigned long ReimsVmwarePciDevice::initialPowerStateForDomainState(IOPMPowerFlags domainState)
{
	return IOService::initialPowerStateForDomainState(domainState);
}

unsigned long ReimsVmwarePciDevice::powerStateForDomainState(IOPMPowerFlags domainState)
{
	return IOService::powerStateForDomainState(domainState);
}

bool ReimsVmwarePciDevice::compareName(OSString *name, OSString **matched) const
{
	return IOService::compareName(name, matched);
}

bool ReimsVmwarePciDevice::matchIds(OSDictionary *table, const char *key, uint32_t id) const
{
	OSString *ids = OSDynamicCast(OSString, table->getObject(key));
	if (!ids)
		return true;
	const char *p = ids->getCStringNoCopy();
	while (*p) {
		if (*p == ' ' || *p == '\t') {
			p++;
			continue;
		}
		uint32_t value, mask;
		if (!parseId(p, &value, &mask))
			return false;
		if ((id & mask) == (value & mask))
			return true;
	}
	return false;
}

bool ReimsVmwarePciDevice::matchPropertyTable(OSDictionary *table)
{
	const uint32_t primary = static_cast<uint32_t>(kDevice) << 16 | kVendor;
	const uint32_t secondary = static_cast<uint32_t>(kSubsystem) << 16 | kSubsystemVendor;
	if (table->getObject("IOPCIMatch") && !matchIds(table, "IOPCIMatch", primary) &&
	    !matchIds(table, "IOPCIMatch", secondary))
		return false;
	return matchIds(table, "IOPCIPrimaryMatch", primary) &&
	       matchIds(table, "IOPCISecondaryMatch", secondary) &&
	       matchIds(table, "IOPCIClassMatch", kClassCode << 8);
}

bool ReimsVmwarePciDevice::matchPropertyTable(OSDictionary *table, SInt32 *score)
{
	return matchPropertyTable(table);
}

IOService *ReimsVmwarePciDevice::matchLocation(IOService *client)
{
	return this;
}

IOReturn ReimsVmwarePciDevice::getResources()
{
	return kIOReturnSuccess;
}

OSObject *ReimsVmwarePciDevice::getProperty(const OSSymbol *key) const
{
	return IOService::getProperty(key);
}

IOReturn ReimsVmwarePciDevice::setProperties(OSObject *properties)
{
	return IOService::setProperties(properties);
}

IOReturn ReimsVmwarePciDevice::callPlatformFunction(const OSSymbol *functionName,
                                                    bool waitForFunction, void *p1, void *p2,
                                                    void *p3, void *p4)
{
	return IOService::callPlatformFunction(functionName, waitForFunction, p1, p2, p3, p4);
}

IOReturn ReimsVmwarePciDevice::callPlatformFunction(const char *functionName, bool waitForFunction,
                                                    void *p1, void *p2, void *p3, void *p4)
{
	return IOService::callPlatformFunction(functionName, waitForFunction, p1, p2, p3, p4);
}

IODeviceMemory *ReimsVmwarePciDevice::getDeviceMemoryWithIndex(unsigned int index)
{
	return IOService::getDeviceMemoryWithIndex(index);
}

// The one vector: edge-triggered MSI-X, as the driver looks for (ReimsGraphics::start).
IOReturn ReimsVmwarePciDevice::getInterruptType(int source, int *interruptType)
{
	if (source != 0 || !interruptType)
		return kIOReturnNoInterrupt;
	*interruptType = kIOInterruptTypeEdge | kIOInterruptTypePCIMessagedX;
	return kIOReturnSuccess;
}

IOReturn ReimsVmwarePciDevice::registerInterrupt(int source, OSObject *newTarget,
                                                 IOInterruptAction newHandler, void *newRefCon)
{
	if (source != 0 || !newHandler)
		return kIOReturnNoInterrupt;
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
	const bool taken = handler != nullptr;
	if (!taken) {
		target = newTarget;
		handler = newHandler;
		refCon = newRefCon;
		enabled = false;
	}
	IOSimpleLockUnlockEnableInterrupt(lock, state);
	return taken ? kIOReturnNoResources : kIOReturnSuccess;
}

IOReturn ReimsVmwarePciDevice::unregisterInterrupt(int source)
{
	if (source != 0)
		return kIOReturnNoInterrupt;
	// After any call in flight (dispatch holds dispatchLock across it).
	IOInterruptState outer = IOSimpleLockLockDisableInterrupt(dispatchLock);
	IOSimpleLockLock(lock);
	target = nullptr;
	handler = nullptr;
	refCon = nullptr;
	enabled = false;
	IOSimpleLockUnlock(lock);
	IOSimpleLockUnlockEnableInterrupt(dispatchLock, outer);
	return kIOReturnSuccess;
}

IOReturn ReimsVmwarePciDevice::enableInterrupt(int source)
{
	if (source != 0)
		return kIOReturnNoInterrupt;
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
	enabled = handler != nullptr;
	IOSimpleLockUnlockEnableInterrupt(lock, state);
	return kIOReturnSuccess;
}

IOReturn ReimsVmwarePciDevice::disableInterrupt(int source)
{
	if (source != 0)
		return kIOReturnNoInterrupt;
	IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
	enabled = false;
	IOSimpleLockUnlockEnableInterrupt(lock, state);
	return kIOReturnSuccess;
}

IOReturn ReimsVmwarePciDevice::causeInterrupt(int source)
{
	if (source != 0)
		return kIOReturnNoInterrupt;
	dispatch(1);
	return kIOReturnSuccess;
}

void ReimsVmwarePciDevice::dispatch(uint32_t pending)
{
	if (!pending)
		return;
	IOInterruptState outer = IOSimpleLockLockDisableInterrupt(dispatchLock);
	IOSimpleLockLock(lock);
	OSObject *t = target;
	IOInterruptAction h = enabled ? handler : nullptr;
	void *r = refCon;
	IOSimpleLockUnlock(lock);
	if (h)
		h(t, r, this, 0);
	IOSimpleLockUnlockEnableInterrupt(dispatchLock, outer);
}

// The config space is the shadow: only the command register takes writes; the IDs and the BARs
// stay as the RAM is reserved. The offset-only accessors other kexts call reach these through
// IOPCIDevice's extendedConfigRead/Write.
UInt32 ReimsVmwarePciDevice::configRead32(IOPCIAddressSpace, UInt8 offset)
{
	return OSReadLittleInt32(config, offset & 0xfc);
}

void ReimsVmwarePciDevice::configWrite32(IOPCIAddressSpace, UInt8 offset, UInt32 data)
{
	if ((offset & 0xfc) == kIOPCIConfigCommand)
		OSWriteLittleInt16(config, kIOPCIConfigCommand, static_cast<UInt16>(data));
}

UInt16 ReimsVmwarePciDevice::configRead16(IOPCIAddressSpace, UInt8 offset)
{
	return OSReadLittleInt16(config, offset & 0xfe);
}

void ReimsVmwarePciDevice::configWrite16(IOPCIAddressSpace, UInt8 offset, UInt16 data)
{
	if ((offset & 0xfe) == kIOPCIConfigCommand)
		OSWriteLittleInt16(config, kIOPCIConfigCommand, data);
}

UInt8 ReimsVmwarePciDevice::configRead8(IOPCIAddressSpace, UInt8 offset)
{
	return config[offset];
}

void ReimsVmwarePciDevice::configWrite8(IOPCIAddressSpace, UInt8 offset, UInt8 data)
{
	if (offset == kIOPCIConfigCommand || offset == kIOPCIConfigCommand + 1)
		config[offset] = data;
}

IOReturn ReimsVmwarePciDevice::saveDeviceState(IOOptionBits options)
{
	return kIOReturnSuccess;
}

IOReturn ReimsVmwarePciDevice::restoreDeviceState(IOOptionBits options)
{
	return kIOReturnSuccess;
}

UInt32 ReimsVmwarePciDevice::setConfigBits(UInt8 offset, UInt32 mask, UInt32 value)
{
	const UInt32 was = configRead32(space, offset);
	configWrite32(space, offset, (was & ~mask) | (value & mask));
	return was;
}

bool ReimsVmwarePciDevice::setMemoryEnable(bool enable)
{
	return setConfigBits(kIOPCIConfigCommand, kIOPCICommandMemorySpace,
	                     enable ? kIOPCICommandMemorySpace : 0) &
	       kIOPCICommandMemorySpace;
}

bool ReimsVmwarePciDevice::setIOEnable(bool enable, bool exclusive)
{
	return false;
}

bool ReimsVmwarePciDevice::setBusMasterEnable(bool enable)
{
	return setConfigBits(kIOPCIConfigCommand, kIOPCICommandBusMaster,
	                     enable ? kIOPCICommandBusMaster : 0) &
	       kIOPCICommandBusMaster;
}

UInt32 ReimsVmwarePciDevice::findPCICapability(UInt8 capabilityID, UInt8 *offset)
{
	return 0;
}

UInt8 ReimsVmwarePciDevice::getBusNumber()
{
	return 0;
}

UInt8 ReimsVmwarePciDevice::getDeviceNumber()
{
	return kDeviceNumber;
}

UInt8 ReimsVmwarePciDevice::getFunctionNumber()
{
	return 0;
}

// IODeviceMemory::withRange makes plain IOMemoryDescriptors (the kernel defines no
// IODeviceMemory metaclass any more), so the entries are taken as they are, as IOService's
// getDeviceMemoryWithIndex takes them.
IODeviceMemory *ReimsVmwarePciDevice::getDeviceMemoryWithRegister(UInt8 reg)
{
	for (unsigned int i = 0;; i++) {
		IODeviceMemory *bar = getDeviceMemoryWithIndex(i);
		if (!bar || (bar->getTag() & 0xff) == reg)
			return bar;
	}
}

// The BARs are RAM the host maps write-back: a mapping that asks for no cache mode gets
// write-back too, not the uncached mode device memory gets by default.
IOMemoryMap *ReimsVmwarePciDevice::mapDeviceMemoryWithRegister(UInt8 reg, IOOptionBits options)
{
	IODeviceMemory *bar = getDeviceMemoryWithRegister(reg);
	if (!bar)
		return nullptr;
	if ((options & kIOMapCacheMask) == kIOMapDefaultCache)
		options |= kIOMapCopybackCache;
	return bar->map(options);
}

IODeviceMemory *ReimsVmwarePciDevice::ioDeviceMemory()
{
	return nullptr;
}

void ReimsVmwarePciDevice::ioWrite32(UInt16, UInt32, IOMemoryMap *) {}
void ReimsVmwarePciDevice::ioWrite16(UInt16, UInt16, IOMemoryMap *) {}
void ReimsVmwarePciDevice::ioWrite8(UInt16, UInt8, IOMemoryMap *) {}

UInt32 ReimsVmwarePciDevice::ioRead32(UInt16, IOMemoryMap *)
{
	return 0xffffffff;
}

UInt16 ReimsVmwarePciDevice::ioRead16(UInt16, IOMemoryMap *)
{
	return 0xffff;
}

UInt8 ReimsVmwarePciDevice::ioRead8(UInt16, IOMemoryMap *)
{
	return 0xff;
}

bool ReimsVmwarePciDevice::hasPCIPowerManagement(IOOptionBits state)
{
	return false;
}

IOReturn ReimsVmwarePciDevice::enablePCIPowerManagement(IOOptionBits state)
{
	return kIOReturnUnsupported;
}

UInt32 ReimsVmwarePciDevice::extendedFindPCICapability(UInt32 capabilityID, IOByteCount *offset)
{
	return 0;
}

IOReturn ReimsVmwarePciDevice::configureInterrupts(UInt32 interruptType, UInt32 numRequired,
                                                   UInt32 numRequested, IOOptionBits options)
{
	return kIOReturnSuccess;
}

IOReturn ReimsVmwarePciDevice::deviceMemoryRead(uint8_t memoryIndex, uint64_t offset, void *data,
                                                uint8_t size, IOOptionBits options)
{
	return kIOReturnUnsupported;
}

IOReturn ReimsVmwarePciDevice::deviceMemoryWrite(uint8_t memoryIndex, uint64_t offset,
                                                 uint64_t data, uint8_t size, IOOptionBits options)
{
	return kIOReturnUnsupported;
}

OSDefineMetaClassAndStructors(ReimsVmwareBridge, IOService)

bool ReimsVmwareBridge::number(const char *key, uint64_t *value)
{
	OSNumber *n = OSDynamicCast(OSNumber, getProperty(key));
	if (!n)
		return false;
	*value = n->unsigned64BitValue();
	return true;
}

bool ReimsVmwareBridge::start(IOService *provider)
{
	if (!IOService::start(provider))
		return false;
	// Apart from the device: whether or not a host serves it, apps don't see the VM.
	reimsInstallVmPresent();
	if (!number("ReimsBar0", &bar0) || !number("ReimsBar2", &bar2) ||
	    !number("ReimsBar2Length", &bar2Length)) {
		IOLog("ReimsVmware: no ReimsBar0, ReimsBar2 or ReimsBar2Length: not starting\n");
		return false;
	}
	// The BARs are RAM the firmware sets aside (OpenCore's UEFI/ReservedMemory); a reservation
	// that failed sets nothing aside, and the RAM is the kernel's own: touch none of it then, and
	// give the host no heartbeat.
	if (!firmwareReserved(bar0, bar2 + bar2Length)) {
		IOLog("ReimsVmware: the boot's memory map does not reserve 0x%llx-0x%llx for the BARs: "
		      "the firmware did not set them aside: not starting\n",
		      bar0, bar2 + bar2Length);
		return false;
	}
	controlMemory = IODeviceMemory::withRange(bar0, PAGE_SIZE);
	controlMap = controlMemory ? controlMemory->map(kIOMapCopybackCache) : nullptr;
	if (!controlMap) {
		IOLog("ReimsVmware: BAR 0 at 0x%llx not mapped: not starting\n", bar0);
		OSSafeReleaseNULL(controlMemory);
		return false;
	}
	words = reinterpret_cast<volatile uint32_t *>(controlMap->getVirtualAddress());
	stopping = false;
	ended = false;
	retain();
	if (kernel_thread_start(threadMain, this, &thread) != KERN_SUCCESS) {
		release();
		OSSafeReleaseNULL(controlMap);
		OSSafeReleaseNULL(controlMemory);
		IOLog("ReimsVmware: no thread: not starting\n");
		return false;
	}
	IOLog("ReimsVmware: BAR 0 at 0x%llx, BAR 2 at 0x%llx (0x%llx bytes)\n", bar0, bar2, bar2Length);
	registerService();
	return true;
}

void ReimsVmwareBridge::stop(IOService *provider)
{
	stopping = true;
	while (!ended)
		IOSleep(10);
	if (nub) {
		nub->terminate();
		OSSafeReleaseNULL(nub);
	}
	OSSafeReleaseNULL(controlMap);
	OSSafeReleaseNULL(controlMemory);
	IOService::stop(provider);
}

void ReimsVmwareBridge::threadMain(void *self, wait_result_t)
{
	ReimsVmwareBridge *bridge = static_cast<ReimsVmwareBridge *>(self);
	bridge->run();
	bridge->ended = true;
	thread_deallocate(bridge->thread);
	bridge->release();
}

void ReimsVmwareBridge::run()
{
	uint32_t beat = 0;
	// A magic in the page now is another boot's host's (guest RAM outlives a reset): only a host
	// that writes it again serves this boot (RgfxRegisterMailbox.hpp).
	__atomic_store_n(&words[RGFX_MAILBOX_MAGIC_OFFSET / 4], 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&words[RGFX_MAILBOX_SERVED_OFFSET / 4], 0u, __ATOMIC_RELEASE);
	const uint32_t epoch = waitForHost(&beat);
	if (!epoch || !publish(epoch))
		return;
	const char *why = serve(&beat, epoch);
	if (!why)
		return;
	IOLog("ReimsVmware: %s: taking the device away\n", why);
	withdraw(&beat);
	// One device a boot: the kext keeps what it made for the device for the kernel's life
	// (RgfxRegisterMailbox.hpp). The heartbeat goes on, for the host to tell its user so.
	IOLog("ReimsVmware: no other device until the guest restarts\n");
	while (!stopping) {
		heartbeat(words, &beat);
		IOSleep(250);
	}
}

// The epoch of a host that serves the page; 0 once the bridge stops. A host not found before
// WindowServer starts is too late for this boot: WindowServer aborts at a GPU that arrives while
// it runs, at the login window as on the desktop (macOS 26.7.3: the assertion
// gPendingUpdatePresents->display_number == 0 in WSDisplayPresentUpdateBegin, measured on every
// try; evidence/2026-12-22/hot-add/). So the page then says so at offset 24
// (RGFX_MAILBOX_SERVED_LATE) and no device comes until the guest restarts; the heartbeat goes on,
// for the host to tell its user.
uint32_t ReimsVmwareBridge::waitForHost(uint32_t *beat)
{
	bool told = false, late = false;
	while (!stopping) {
		if (!late && windowServerStarted()) {
			late = true;
			__atomic_store_n(&words[RGFX_MAILBOX_SERVED_OFFSET / 4], RGFX_MAILBOX_SERVED_LATE,
			                 __ATOMIC_RELEASE);
			IOLog("ReimsVmware: WindowServer started before the host served BAR 0: no device until "
			      "the guest restarts (WindowServer aborts at a GPU that arrives while it runs)\n");
		}
		const uint32_t epoch = words[RGFX_MAILBOX_EPOCH_OFFSET / 4];
		if (!late &&
		    __atomic_load_n(&words[RGFX_MAILBOX_MAGIC_OFFSET / 4], __ATOMIC_ACQUIRE) ==
		        RGFX_MAILBOX_MAGIC &&
		    words[RGFX_MAILBOX_VERSION_OFFSET / 4] == RGFX_MAILBOX_VERSION && epoch) {
			__atomic_store_n(&hostServedThisBoot, 1u, __ATOMIC_RELEASE);
			return epoch;
		}
		// The heartbeat tells the host the firmware set the BARs' RAM aside in this boot: it
		// writes nothing there before it sees the count step (RgfxRegisterMailbox.hpp).
		heartbeat(words, beat);
		if (!told) {
			IOLog("ReimsVmware: waiting for the host to serve BAR 0\n");
			told = true;
		}
		IOSleep(250);
	}
	return 0;
}

bool ReimsVmwareBridge::publish(uint32_t epoch)
{
	IOLog("ReimsVmware: the host serves BAR 0 (epoch %u): publishing the device\n", epoch);
	setProperty("ReimsHostEpoch", epoch, 32);
	IOService *hostBridge =
	    IOService::waitForMatchingService(IOService::serviceMatching(kHostBridgeClass), kHostBridgeWaitNs);
	if (!hostBridge) {
		IOLog("ReimsVmware: no %s to put the device under: not publishing it\n", kHostBridgeClass);
		return false;
	}
	nub = ReimsVmwarePciDevice::withBars(bar0, PAGE_SIZE, bar2, bar2Length);
	const bool attached = nub && nub->attach(hostBridge);
	hostBridge->release();
	if (!attached) {
		IOLog("ReimsVmware: the device was not made\n");
		OSSafeReleaseNULL(nub);
		return false;
	}
	__atomic_store_n(&words[RGFX_MAILBOX_SERVED_OFFSET / 4], epoch, __ATOMIC_RELEASE);
	nub->registerService();
	return true;
}

// Takes the vector's interrupts to the driver until the host of `epoch` stops serving the page:
// what ended it, or nullptr once the bridge stops.
const char *ReimsVmwareBridge::serve(uint32_t *beat, uint32_t epoch)
{
	// Spun on for as long as the host's word at RGFX_MAILBOX_SPIN_OFFSET says after an interrupt,
	// then polled every 50 us until 50 ms after it, then every 1 ms. A sleep ends early on the
	// interrupt the host delivers over the SVGA device's borrowed line (ReimsSvgaScanout calls
	// reimsHostKick), so a host that raises a vector is taken at once where the backend has that
	// line; without it, a sleep ends on the guest's timer, whose tick is about 0.5 ms here
	// (VMware's on a Windows host), so a 50 us wait takes about 0.45 ms, and a completion waited on
	// would wait that out; one that follows the last within the spin is taken at once
	// (evidence/2026-12-22/wake/). The guest's heartbeat goes on every 250 ms, for a host started
	// later.
	uint64_t busy = 0, beatEvery = 0, hostGone = 0, spin = 0;
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &busy);
	nanoseconds_to_absolutetime(250 * NSEC_PER_MSEC, &beatEvery);
	nanoseconds_to_absolutetime(RGFX_MAILBOX_HOST_GONE_NS, &hostGone);
	uint64_t last = 0, lastBeat = mach_absolute_time(), hostStepped = lastBeat;
	uint32_t hostBeat = words[RGFX_MAILBOX_HOST_BEAT_OFFSET / 4];
	uint32_t spinUs = 0;
	while (!stopping) {
		// Read before it is taken: a spin of exchanges would take the host's line from it at each.
		uint32_t pending = __atomic_load_n(&words[RGFX_MAILBOX_PENDING_OFFSET / 4], __ATOMIC_ACQUIRE);
		if (pending)
			pending = __atomic_exchange_n(&words[RGFX_MAILBOX_PENDING_OFFSET / 4], 0u,
			                              __ATOMIC_ACQ_REL);
		const uint64_t now = mach_absolute_time();
		if (pending) {
			nub->dispatch(pending);
			last = now;
		}
		if (now - lastBeat >= beatEvery) {
			heartbeat(words, beat);
			lastBeat = now;
		}
		if (__atomic_load_n(&words[RGFX_MAILBOX_MAGIC_OFFSET / 4], __ATOMIC_ACQUIRE) !=
		    RGFX_MAILBOX_MAGIC)
			return "the host stopped serving BAR 0";
		if (words[RGFX_MAILBOX_EPOCH_OFFSET / 4] != epoch)
			return "the host started over";
		const uint32_t seen = words[RGFX_MAILBOX_HOST_BEAT_OFFSET / 4];
		if (seen != hostBeat) {
			hostBeat = seen;
			hostStepped = now;
		} else if (now - hostStepped >= hostGone) {
			return "the host's heartbeat stopped";
		}
		const uint32_t spinNow = words[RGFX_MAILBOX_SPIN_OFFSET / 4];
		if (spinNow != spinUs) {
			spinUs = spinNow;
			nanoseconds_to_absolutetime(static_cast<uint64_t>(spinUs) * NSEC_PER_USEC, &spin);
			IOLog("ReimsVmware: the host of epoch %u has the thread spin %u us after an interrupt\n",
			      epoch, spinUs);
		}
		if (now - last < spin) {
			__builtin_ia32_pause();
			continue;
		}
		assert_wait_timeout(reinterpret_cast<event_t>(&hostKickEvent), THREAD_UNINT,
		                    now - last < busy ? 50 : 1000, NSEC_PER_USEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	return nullptr;
}

// The device leaves as a device pulled out does: IOKit stops its drivers, whose stop ends every
// wait on the device (ReimsGraphics::quiesce; the host answers nothing now, and an access answers
// all ones at once), and the nub leaves the host bridge once they all have. Then offset 24 says
// the guest's device is spent, which a host starting over reads.
//
// The nub stays the bridge's, never freed: AGPM's controller keeps the AGPM it made for each GPU
// for good, with a pointer to the GPU it holds no reference on, and reads the GPU's name through
// it whenever an AppleGraphicsDeviceControl is published (AGPMController::DevHandlerAGDC). A
// freed nub there is a panic.
void ReimsVmwareBridge::withdraw(uint32_t *beat)
{
	nub->terminate();
	uint64_t every = 0;
	nanoseconds_to_absolutetime(5 * NSEC_PER_SEC, &every);
	const uint64_t since = mach_absolute_time();
	uint64_t told = since;
	while (nub->getProvider() && !stopping) {
		heartbeat(words, beat);
		IOSleep(50);
		const uint64_t now = mach_absolute_time();
		if (now - told >= every) {
			uint64_t ns = 0;
			absolutetime_to_nanoseconds(now - since, &ns);
			IOLog("ReimsVmware: the device's drivers have not all stopped after %llu s\n",
			      ns / NSEC_PER_SEC);
			told = now;
		}
	}
	__atomic_store_n(&words[RGFX_MAILBOX_SERVED_OFFSET / 4], RGFX_MAILBOX_SERVED_SPENT,
	                 __ATOMIC_RELEASE);
	IOLog("ReimsVmware: the device is gone\n");
}
