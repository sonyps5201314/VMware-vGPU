/*
 * ReimsVmwarePci: the reims-graphics device (PCI 1234:5247) as a VMware guest finds it.
 *
 * VMware maps no device of a host process's into the guest, so the device's BARs are ranges of
 * the guest's own RAM, kept from macOS by OpenCore's UEFI > ReservedMemory, which the host
 * program reaches through its view of the guest's RAM:
 *   BAR 0  one page: the register mailbox (RgfxRegisterMailbox.hpp, in the fork's guest/kext)
 *   BAR 2  the device's region, 1 GiB
 *
 * ReimsVmwareBridge, on IOResources, maps BAR 0's page, waits for the host to serve it, and then
 * publishes ReimsVmwarePciDevice: an IOPCIDevice of its own that answers its config space, its
 * BARs and its one MSI-X vector from memory, so that the unchanged ReimsGraphics,
 * RgfxAccelerator and RgfxDeviceControl match and drive it as they drive QEMU's device. The
 * vector's interrupts are bits the host sets in BAR 0's page; the bridge's thread takes them and
 * calls the handler the driver registered, with interrupts disabled, as a primary interrupt
 * would. When the host stops, restarts or dies, the bridge takes the device away as a device
 * pulled out; the kext drives one device a boot, so the next is the next boot's
 * (RgfxRegisterMailbox.hpp).
 */

#ifndef REIMS_VMWARE_PCI_HPP
#define REIMS_VMWARE_PCI_HPP

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/thread.h>

class ReimsVmwarePciDevice : public IOPCIDevice {
	OSDeclareDefaultStructors(ReimsVmwarePciDevice)

public:
	// A device whose BAR 0 is the `bar0Length` bytes at guest physical `bar0` and whose BAR 2 the
	// `bar2Length` at `bar2`; nullptr where the kernel refuses its memory.
	static ReimsVmwarePciDevice *withBars(uint64_t bar0, uint64_t bar0Length, uint64_t bar2,
	                                      uint64_t bar2Length);
	// Hands the vector's handler the interrupts the host raised, `pending` a bit per vector:
	// every vector is the one MSI-X vector the driver registered (vector 0).
	void dispatch(uint32_t pending);

	bool init(OSDictionary *table) override;
	bool init(IORegistryEntry *from, const IORegistryPlane *plane) override;
	void free() override;
	bool attach(IOService *provider) override;
	void detach(IOService *provider) override;
	void detachFromChild(IORegistryEntry *child, const IORegistryPlane *plane) override;
	void detachAbove(const IORegistryPlane *plane) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	                       OSDictionary *properties, IOUserClient **client) override;
	bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;
	void handleClose(IOService *forClient, IOOptionBits options) override;
	IOReturn requestProbe(IOOptionBits options) override;

	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
	                                IOService *whatDevice) override;
	IOReturn setPowerState(unsigned long state, IOService *device) override;
	IOReturn addPowerChild(IOService *child) override;
	IOReturn removePowerChild(IOPowerConnection *child) override;
	unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) override;
	unsigned long initialPowerStateForDomainState(IOPMPowerFlags domainState) override;
	unsigned long powerStateForDomainState(IOPMPowerFlags domainState) override;

	bool compareName(OSString *name, OSString **matched = 0) const override;
	bool matchPropertyTable(OSDictionary *table) override;
	bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;
	IOService *matchLocation(IOService *client) override;
	IOReturn getResources() override;
	using IOService::getProperty;
	OSObject *getProperty(const OSSymbol *key) const override;
	IOReturn setProperties(OSObject *properties) override;
	IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *p1,
	                              void *p2, void *p3, void *p4) override;
	IOReturn callPlatformFunction(const char *functionName, bool waitForFunction, void *p1,
	                              void *p2, void *p3, void *p4) override;
	IODeviceMemory *getDeviceMemoryWithIndex(unsigned int index) override;

	IOReturn getInterruptType(int source, int *interruptType) override;
	IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler,
	                           void *refCon = nullptr) override;
	IOReturn unregisterInterrupt(int source) override;
	IOReturn enableInterrupt(int source) override;
	IOReturn disableInterrupt(int source) override;
	IOReturn causeInterrupt(int source) override;

	UInt32 configRead32(IOPCIAddressSpace space, UInt8 offset) override;
	void configWrite32(IOPCIAddressSpace space, UInt8 offset, UInt32 data) override;
	UInt16 configRead16(IOPCIAddressSpace space, UInt8 offset) override;
	void configWrite16(IOPCIAddressSpace space, UInt8 offset, UInt16 data) override;
	UInt8 configRead8(IOPCIAddressSpace space, UInt8 offset) override;
	void configWrite8(IOPCIAddressSpace space, UInt8 offset, UInt8 data) override;
	IOReturn saveDeviceState(IOOptionBits options = 0) override;
	IOReturn restoreDeviceState(IOOptionBits options = 0) override;
	UInt32 setConfigBits(UInt8 offset, UInt32 mask, UInt32 value) override;
	bool setMemoryEnable(bool enable) override;
	bool setIOEnable(bool enable, bool exclusive = false) override;
	bool setBusMasterEnable(bool enable) override;
	UInt32 findPCICapability(UInt8 capabilityID, UInt8 *offset = 0) override;
	UInt8 getBusNumber() override;
	UInt8 getDeviceNumber() override;
	UInt8 getFunctionNumber() override;
	IODeviceMemory *getDeviceMemoryWithRegister(UInt8 reg) override;
	IOMemoryMap *mapDeviceMemoryWithRegister(UInt8 reg, IOOptionBits options = 0) override;
	IODeviceMemory *ioDeviceMemory() override;
	void ioWrite32(UInt16 offset, UInt32 value, IOMemoryMap *map = 0) override;
	void ioWrite16(UInt16 offset, UInt16 value, IOMemoryMap *map = 0) override;
	void ioWrite8(UInt16 offset, UInt8 value, IOMemoryMap *map = 0) override;
	UInt32 ioRead32(UInt16 offset, IOMemoryMap *map = 0) override;
	UInt16 ioRead16(UInt16 offset, IOMemoryMap *map = 0) override;
	UInt8 ioRead8(UInt16 offset, IOMemoryMap *map = 0) override;
	bool hasPCIPowerManagement(IOOptionBits state = 0) override;
	IOReturn enablePCIPowerManagement(IOOptionBits state = 0xffffffff) override;
	UInt32 extendedFindPCICapability(UInt32 capabilityID, IOByteCount *offset = 0) override;
	IOReturn configureInterrupts(UInt32 interruptType, UInt32 numRequired,
	                             UInt32 numRequested, IOOptionBits options = 0) override;
	IOReturn deviceMemoryRead(uint8_t memoryIndex, uint64_t offset, void *data, uint8_t size,
	                          IOOptionBits options = 0) override;
	IOReturn deviceMemoryWrite(uint8_t memoryIndex, uint64_t offset, uint64_t data, uint8_t size,
	                           IOOptionBits options = 0) override;

private:
	bool matchIds(OSDictionary *table, const char *key, uint32_t id) const;

	// The config space: the header, its BARs pointing at the reserved RAM.
	uint8_t config[256];
	// Guards the handler's fields.
	IOSimpleLock *lock;
	// Held, interrupts disabled, across each call of the handler, which an unregister waits out.
	IOSimpleLock *dispatchLock;
	// The driver's handler for vector 0.
	OSObject *target;
	IOInterruptAction handler;
	void *refCon;
	bool enabled;
};

// The nub as published (ReimsVmwarePciDevice::withBars). System Information lists a GPU only
// where its PCI device's class is IOPCIDevice itself: SPDisplaysReporter (macOS 26.7.5) takes the
// IOPCIDevice services whose IOObjectGetClass answer is "IOPCIDevice", so it passed a
// ReimsVmwarePciDevice over, and About This Mac named the SVGA device alone. The nub answers
// IOPCIDevice's metaclass, which OSDynamicCast to IOPCIDevice and IOProviderClass matching take
// as before (nothing casts it to ReimsVmwarePciDevice: the bridge holds it as one), and its own
// again as it is freed, so that OSObject::free counts it off the metaclass that counted it on. A
// plain C++ class: OSDeclareDefaultStructors would give it a getMetaClass of its own.
class ReimsVmwarePciNub final : public ReimsVmwarePciDevice {
public:
	const OSMetaClass *getMetaClass() const override;
	void free() override;

private:
	bool freeing = false;
};

class ReimsVmwareBridge : public IOService {
	OSDeclareDefaultStructors(ReimsVmwareBridge)

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;

private:
	static void threadMain(void *self, wait_result_t result);
	void run();
	uint32_t waitForHost(uint32_t *beat);
	bool publish(uint32_t epoch);
	const char *serve(uint32_t *beat, uint32_t epoch);
	void withdraw(uint32_t *beat);
	bool number(const char *key, uint64_t *value);

	uint64_t bar0;
	uint64_t bar2;
	uint64_t bar2Length;
	IODeviceMemory *controlMemory;
	IOMemoryMap *controlMap;
	volatile uint32_t *words;
	// The device published, and once taken away the same nub, kept for AGPM (withdraw).
	ReimsVmwarePciDevice *nub;
	thread_t thread;
	volatile bool stopping;
	volatile bool ended;
};

// Whether the boot's EFI memory map, which the booter hands the kernel (boot_args), holds
// [start, end) whole as EfiReservedMemoryType: what OpenCore's UEFI/ReservedMemory makes of the
// range where its allocation at that address succeeded, and nothing does where it failed.
bool firmwareReserved(uint64_t start, uint64_t end);

// Whether a host serves this boot's device: ReimsVmwareBridge saw a host's magic in BAR 0's page
// after it cleared the one a former boot left there. ReimsSvgaScanout takes the SVGA device only
// then.
bool hostServed();

// Wakes the bridge's polling thread at once, so it takes the host's pending vectors without waiting
// out its spin and poll. ReimsSvgaScanout calls it from the interrupt the host delivers on the SVGA
// device's borrowed line (the in-process backend's pulse); a no-op where the thread is not waiting.
void reimsHostKick();

// Has kern.hv_vmm_present answer 1 to macOS's updaters and 0 to every other process, through Graft
// (ReimsVmPresent.cpp); nothing in the installer or recovery. ReimsVmwareBridge calls it once as it
// starts, before BSD, while Graft still routes kernel functions.
void reimsInstallVmPresent();

#endif /* REIMS_VMWARE_PCI_HPP */
