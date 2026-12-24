/*
 * ReimsSvgaScanout: see ReimsSvgaScanout.hpp.
 */

#include "ReimsSvgaScanout.hpp"
#include "ReimsVmwarePci.hpp"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <architecture/i386/pio.h>
#include <kern/clock.h>
#include <libkern/OSByteOrder.h>
#include <pexpert/pexpert.h>

namespace {

// The device's interface, from svga_reg.h (Linux's drivers/gpu/drm/vmwgfx/device_include; Mesa's
// svga driver holds the same).
constexpr uint32_t kSvgaId2 = 0x90000002;
enum : uint32_t {
	kRegId = 0,
	kRegEnable = 1,
	kRegVramSize = 15,
	kRegCapabilities = 17,
	kRegMemSize = 19,
	kRegConfigDone = 20,
	kRegSync = 21,
	kRegBusy = 22,
	kRegMemRegs = 30,
	kRegGmrMaxIds = 43,
	kRegTraces = 45,
	kRegGmrsMaxPages = 46,
	kRegMaxPrimaryMem = 50,
	kRegCap2 = 59,
	kRegCursor4On = 70,
	kRegCursor4X = 71,
	kRegCursor4Y = 72,
	kRegCursor4ScreenId = 73,
	kRegCursor4Submit = 74,
};
constexpr uint32_t kEnable = 1;
constexpr uint32_t kEnableHide = 2;
constexpr uint32_t kCapGmr2 = 0x00400000;
constexpr uint32_t kCapScreenObject2 = 0x00800000;
constexpr uint32_t kCapCap2 = 0x80000000;
constexpr uint32_t kCap2ExtraRegs = 0x00004000;
enum : uint32_t {
	kFifoMin = 0,
	kFifoMax = 1,
	kFifoNextCmd = 2,
	kFifoStop = 3,
	kFifoCapabilities = 4,
	kFifoFence = 6,
	kFifoReserved = 14,
	kFifoBusy = 290,
};
constexpr uint32_t kFifoCapReserve = 1u << 6;
constexpr uint32_t kSyncGeneric = 1;
constexpr uint32_t kSyncFifoFull = 2;
enum : uint32_t {
	kCmdDefineAlphaCursor = 22,
	kCmdFence = 30,
	kCmdDefineScreen = 34,
	kCmdDestroyScreen = 35,
	kCmdDefineGmrfb = 36,
	kCmdBlitGmrfbToScreen = 37,
	kCmdDefineGmr2 = 41,
	kCmdRemapGmr2 = 42,
};
// A screen's backing store in VRAM.
constexpr uint32_t kGmrFramebuffer = 0xfffffffe;
constexpr uint32_t kScreenHasRoot = 1;
constexpr uint32_t kScreenIsPrimary = 2;
constexpr uint32_t kScreenObjectBytes = 44;
constexpr uint32_t kRemapPpn64 = 2;
// XRGB8888: 32 bits a pixel at a colour depth of 24; hosts refuse a depth of 32 (vmwgfx_scrn.c).
// The host's frames are BGRA8 in memory, the same bytes.
constexpr uint32_t kFormatXrgb8888 = 32 | (24 << 8);
// SVGA_MAX_CURSOR_CMD_BYTES and SVGA_MAX_CURSOR_CMD_DIMENSION: DEFINE_ALPHA_CURSOR's limits.
constexpr uint32_t kMaxCursorBytes = 40 * 1024;
constexpr uint32_t kMaxCursorSide = 1024;
constexpr uint32_t kCursorShow = 1;
// CURSOR4's position in the screens' common space, not one screen's (vmwgfx_cursor_plane.c).
constexpr uint32_t kAllScreens = 0xffffffff;
// The pages one REMAP_GMR2 takes at most, as Linux sends them (vmwgfx_gmr.c).
constexpr uint32_t kRemapPages = 3968;
constexpr uint32_t kPage = 4096;

// The SVGA block of BAR 0's page (host/reims-vmware-host/src/svga.rs), in 32-bit words.
constexpr uint32_t kBlockOffset = 0x800;
constexpr uint32_t kBlockMagic = 0x47535652; // "RVSG"
enum : uint32_t {
	kBlockMagicWord = 0,
	kBlockBeat = 1,
	kBlockDone = 2,
	kBlockFrame = 4,
	kBlockWidth = 5,
	kBlockHeight = 6,
	kBlockStride = 7,
	kBlockTop = 8,
	kBlockBottom = 9,
	kBlockCursorImage = 10,
	kBlockCursorWidth = 11,
	kBlockCursorHeight = 12,
	kBlockCursorHotX = 13,
	kBlockCursorHotY = 14,
	kBlockCursorMove = 15,
	kBlockCursorX = 16,
	kBlockCursorY = 17,
	kBlockCursorShown = 18,
};
// The cursor's two slots at the mirror's end: image n in slot n & 1, premultiplied BGRA. The
// frames' two buffers lie before them.
constexpr uint32_t kCursorSlot = 64 * 1024;
constexpr uint32_t kCursorArea = 2 * kCursorSlot;

constexpr uint32_t kGmrId = 0;
constexpr uint32_t kScreenId = 0;
// The tick while frames come, and once none came for kIdleAfter ticks. While a blit's fence is
// still to pass the tick is kFenceTickMs: the host writes its next frame only once this driver
// reports the last one done.
constexpr uint32_t kTickMs = 4;
constexpr uint32_t kFenceTickMs = 1;
constexpr uint32_t kIdleTickMs = 16;
constexpr uint32_t kIdleAfter = 250;
constexpr uint32_t kWaitUs = 1000000;
constexpr uint32_t kMaxSide = 8192;
// How long probe() waits for a host to serve the boot's device, and how often it looks: a host
// that runs as the guest boots serves about a second after the bridge's first heartbeat (it
// makes the device in between).
constexpr uint32_t kHostWaitMs = 4000;
constexpr uint32_t kHostPollMs = 50;
// AppleGPUWrangler takes a PCI device for a GPU where its class-code property's top two bytes are
// 0x0003, a display controller; the device shows as an other system peripheral while held.
constexpr uint32_t kDisplayClass = 0x0003;
constexpr uint32_t kHiddenClassCode = 0x088000;

// Set once a probe waited kHostWaitMs for no host. IOKit probes again when the auxiliary kext
// collection with VMwareGfx loads (the first probe comes before it); that probe does not wait
// again, and takes the device only for a host that has served by then.
uint32_t hostGivenUp = 0;

uint32_t bootArg(const char *name, uint32_t fallback) {
	uint32_t value = 0;
	return PE_parse_boot_argn(name, &value, sizeof value) ? value : fallback;
}

} // namespace

OSDefineMetaClassAndStructors(ReimsSvgaScanout, IOService)

IOService *ReimsSvgaScanout::probe(IOService *provider, SInt32 *score) {
	if (bootArg("reimssvga", 1) == 0) {
		IOLog("ReimsSvga: reimssvga=0: the SVGA device is left to VMwareGfx\n");
		return nullptr;
	}
	// Without a host no Reims display comes, and the console needs VMwareGfx's framebuffer: the
	// device is taken only for a host that serves this boot's device.
	uint32_t waited = 0;
	while (!hostServed()) {
		if (__atomic_load_n(&hostGivenUp, __ATOMIC_RELAXED)) {
			IOLog("ReimsSvga: still no host serves the Reims device: the SVGA device is left to "
			      "VMwareGfx\n");
			return nullptr;
		}
		if (waited >= kHostWaitMs) {
			__atomic_store_n(&hostGivenUp, 1u, __ATOMIC_RELAXED);
			IOLog("ReimsSvga: no host served the Reims device within %u ms: the SVGA device is left "
			      "to VMwareGfx\n",
			      kHostWaitMs);
			return nullptr;
		}
		IOSleep(kHostPollMs);
		waited += kHostPollMs;
	}
	IOLog("ReimsSvga: a host serves the Reims device (waited %u ms): taking the SVGA device\n",
	      waited);
	return IOService::probe(provider, score);
}

bool ReimsSvgaScanout::number(const char *key, uint64_t *value) {
	OSNumber *n = OSDynamicCast(OSNumber, getProperty(key));
	if (!n) {
		return false;
	}
	*value = n->unsigned64BitValue();
	return true;
}

bool ReimsSvgaScanout::start(IOService *provider) {
	if (!IOService::start(provider)) {
		return false;
	}
	pci = OSDynamicCast(IOPCIDevice, provider);
	uint64_t mailbox = 0;
	if (!pci || !number("ReimsMailbox", &mailbox) || !number("ReimsSvgaMirror", &mirror) ||
	    !number("ReimsSvgaMirrorLength", &mirrorLength)) {
		IOLog("ReimsSvga: no PCI device, ReimsMailbox, ReimsSvgaMirror or ReimsSvgaMirrorLength: "
		      "not starting\n");
		return false;
	}
	// The host writes the mirror once the block says so: say so only where the firmware set the
	// mirror aside, which the kernel's own RAM would be otherwise.
	if ((mirror | mirrorLength) & (kPage - 1) || mirrorLength <= kCursorArea ||
	    !firmwareReserved(mirror, mirror + mirrorLength) ||
	    !firmwareReserved(mailbox, mailbox + kPage)) {
		IOLog("ReimsSvga: the boot's memory map does not reserve the mirror 0x%llx-0x%llx and BAR "
		      "0's page 0x%llx: not starting\n",
		      mirror, mirror + mirrorLength, mailbox);
		return false;
	}
	pages = static_cast<uint32_t>(mirrorLength / kPage);
	if (!pci->open(this)) {
		IOLog("ReimsSvga: the SVGA device is open elsewhere: not starting\n");
		return false;
	}
	opened = true;
	pci->setIOEnable(true);
	pci->setMemoryEnable(true);
	pci->setBusMasterEnable(true);
	if (!checkDevice()) {
		teardown();
		return false;
	}
	// System Information, and About This Mac's "Graphics", name a GPU by its PCI device's `model`:
	// VMware's SVGA device has none, and VMwareGfx sets none either, so both said "Unknown".
	if (!pci->getProperty("model")) {
		static const char kModel[] = "VMware SVGA II";
		if (OSData *model = OSData::withBytes(kModel, sizeof kModel)) {
			pci->setProperty("model", model);
			model->release();
		}
	}
	mailboxMemory = IODeviceMemory::withRange(mailbox, kPage);
	mailboxMap = mailboxMemory ? mailboxMemory->map(kIOMapCopybackCache) : nullptr;
	if (!mailboxMap) {
		IOLog("ReimsSvga: BAR 0's page at 0x%llx not mapped: not starting\n", mailbox);
		teardown();
		return false;
	}
	block = reinterpret_cast<volatile uint32_t *>(mailboxMap->getVirtualAddress() + kBlockOffset);
	cursorMemory = IODeviceMemory::withRange(mirror + mirrorLength - kCursorArea, kCursorArea);
	cursorMap = cursorMemory ? cursorMemory->map(kIOMapCopybackCache) : nullptr;
	cursorCommand = IONew(uint32_t, kCursorCommandWords);
	if (!cursorMap || !cursorCommand) {
		IOLog("ReimsSvga: the mirror's cursor slots not mapped: not starting\n");
		teardown();
		return false;
	}
	cursorSlots = reinterpret_cast<const volatile uint8_t *>(cursorMap->getVirtualAddress());
	workLoop = IOWorkLoop::workLoop();
	timer = IOTimerEventSource::timerEventSource(this, &ReimsSvgaScanout::tick);
	if (!workLoop || !timer || workLoop->addEventSource(timer) != kIOReturnSuccess) {
		IOLog("ReimsSvga: no work loop or timer: not starting\n");
		teardown();
		return false;
	}
	// Take the device's message-signalled interrupt for the host's pulse (best effort, after the
	// work loop it is added to): enabling it turns the device's interrupt route on, which is what
	// lets the host deliver on it.
	armHostKick();
	// A frame the host published before the magic below is a former boot's (the host writes
	// nothing until it sees the magic): it is taken as shown, and the first to show is the next,
	// which the host publishes whole once it sees the driver. The host may write either buffer
	// meanwhile.
	uint32_t frame = __atomic_load_n(&block[kBlockFrame], __ATOMIC_ACQUIRE);
	__atomic_store_n(&block[kBlockDone], frame, __ATOMIC_RELEASE);
	blittedFrame = frame;
	block[kBlockBeat] = beat;
	__atomic_store_n(&block[kBlockMagicWord], kBlockMagic, __ATOMIC_RELEASE);
	hideFromWrangler();
	timer->setTimeoutMS(kTickMs);
	registerService();
	IOLog("ReimsSvga: mirror 0x%llx-0x%llx (%u pages), waiting for the host's frames after %u\n",
	      mirror, mirror + mirrorLength, pages, frame);
	return true;
}

void ReimsSvgaScanout::stop(IOService *provider) {
	teardown();
	IOService::stop(provider);
}

// AppleGPUWrangler registers a GPU for each PCI device whose class-code property says a display
// controller, and WindowServer waits at startup until every GPU is published, or 60 s
// (GPUWranglerWaitForPublish timed out), before it opens a framebuffer. Under this driver the SVGA
// device has no framebuffer, accelerator or device control, and the wrangler never published it:
// the Reims display's first frame came a minute late. The wrangler looks at PCI devices about 5 s
// into the boot, after this driver starts (about 2 s), and reads the property alone; the device's
// config space keeps its class.
void ReimsSvgaScanout::hideFromWrangler() {
	OSData *code = OSDynamicCast(OSData, pci->getProperty("class-code"));
	uint32_t value = 0;
	if (!code || code->getLength() != sizeof value) {
		return;
	}
	memcpy(&value, code->getBytesNoCopy(), sizeof value);
	value = OSSwapLittleToHostInt32(value);
	if (value >> 16 != kDisplayClass) {
		return;
	}
	const uint32_t hidden = OSSwapHostToLittleInt32(kHiddenClassCode);
	OSData *replacement = OSData::withBytes(&hidden, sizeof hidden);
	if (!replacement) {
		return;
	}
	code->retain();
	savedClassCode = code;
	pci->setProperty("class-code", replacement);
	replacement->release();
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	IOLog("ReimsSvga: class-code 0x%06x shown as 0x%06x from %llu ms, for AppleGPUWrangler to "
	      "count no GPU here\n",
	      value, kHiddenClassCode, ns / 1000000);
}

uint32_t ReimsSvgaScanout::readReg(uint32_t index) {
	outl(port, index);
	return inl(port + 1);
}

void ReimsSvgaScanout::writeReg(uint32_t index, uint32_t value) {
	outl(port, index);
	outl(port + 1, value);
}

// The device's version and capabilities, as vmwgfx_drv.c reads them, and its FIFO's memory.
bool ReimsSvgaScanout::checkDevice() {
	IODeviceMemory *io = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
	if (!io) {
		IOLog("ReimsSvga: no I/O BAR 0\n");
		return false;
	}
	port = static_cast<uint16_t>(io->getPhysicalAddress());
	writeReg(kRegId, kSvgaId2);
	if (readReg(kRegId) != kSvgaId2) {
		IOLog("ReimsSvga: the device at port 0x%x is not SVGA II\n", port);
		return false;
	}
	caps = readReg(kRegCapabilities);
	caps2 = (caps & kCapCap2) ? readReg(kRegCap2) : 0;
	if ((caps & (kCapGmr2 | kCapScreenObject2)) != (kCapGmr2 | kCapScreenObject2)) {
		IOLog("ReimsSvga: capabilities 0x%08x lack GMR2 or Screen Object 2\n", caps);
		return false;
	}
	fifoBytes = readReg(kRegMemSize);
	gmrMaxIds = readReg(kRegGmrMaxIds);
	gmrMaxPages = readReg(kRegGmrsMaxPages);
	vramBytes = readReg(kRegVramSize);
	primaryBytes = readReg(kRegMaxPrimaryMem);
	if (gmrMaxIds <= kGmrId || (gmrMaxPages && pages > gmrMaxPages)) {
		IOLog("ReimsSvga: the mirror's %u pages exceed the GMRs (%u ids, %u pages)\n", pages,
		      gmrMaxIds, gmrMaxPages);
		return false;
	}
	fifoMap = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
	if (!fifoMap || fifoMap->getLength() < fifoBytes || fifoBytes < 2 * kPage) {
		IOLog("ReimsSvga: the FIFO (%u bytes) is not mapped\n", fifoBytes);
		return false;
	}
	fifo = reinterpret_cast<volatile uint32_t *>(fifoMap->getVirtualAddress());
	IOLog("ReimsSvga: port 0x%x, caps 0x%08x caps2 0x%08x, FIFO %u bytes, VRAM %u, primary %u, "
	      "GMR ids %u pages %u\n",
	      port, caps, caps2, fifoBytes, vramBytes, primaryBytes, gmrMaxIds, gmrMaxPages);
	return true;
}

// The FIFO, as vmwgfx_cmd.c brings it up: enabled but hidden until it is configured, then the
// mirror's GMR.
bool ReimsSvgaScanout::enable() {
	savedEnable = readReg(kRegEnable);
	savedConfigDone = readReg(kRegConfigDone);
	savedTraces = readReg(kRegTraces);
	configured = true;
	// Whatever the firmware's framebuffer left queued.
	if (savedConfigDone && !waitIdle()) {
		return false;
	}
	writeReg(kRegEnable, kEnable | kEnableHide);
	writeReg(kRegTraces, 0);
	uint32_t min = readReg(kRegMemRegs) * 4;
	if (min < kPage) {
		min = kPage;
	}
	fifo[kFifoMin] = min;
	fifo[kFifoMax] = fifoBytes;
	__sync_synchronize();
	fifo[kFifoNextCmd] = min;
	fifo[kFifoStop] = min;
	fifo[kFifoBusy] = 0;
	__sync_synchronize();
	writeReg(kRegConfigDone, 1);
	reserve = (fifo[kFifoCapabilities] & kFifoCapReserve) != 0;
	writeReg(kRegEnable, kEnable);
	// The cursor hidden until the host gives its place (cursorStep).
	if (caps2 & kCap2ExtraRegs) {
		writeReg(kRegCursor4On, 0);
		writeReg(kRegCursor4Submit, 1);
	}
	return defineGmr();
}

// Writes `count` words into the FIFO as one command run and tells the device (vmwgfx_cmd.c's
// reserve and commit, the run copied in place, across the ring's end where it wraps).
bool ReimsSvgaScanout::submit(const uint32_t *words, uint32_t count) {
	uint32_t min = fifo[kFifoMin];
	uint32_t max = fifo[kFifoMax];
	uint32_t bytes = count * 4;
	if (bytes == 0 || bytes >= max - min) {
		return false;
	}
	uint32_t next = fifo[kFifoNextCmd];
	for (uint32_t us = 0;; us += 10) {
		uint32_t stop = fifo[kFifoStop];
		uint32_t room = next >= stop ? (max - next) + (stop - min) : stop - next;
		if (room > bytes) {
			break;
		}
		if (us >= kWaitUs) {
			IOLog("ReimsSvga: the FIFO stayed full\n");
			return false;
		}
		writeReg(kRegSync, kSyncFifoFull);
		IODelay(10);
	}
	if (reserve) {
		fifo[kFifoReserved] = bytes;
	}
	uint32_t at = next;
	for (uint32_t i = 0; i < count; i++) {
		fifo[at / 4] = words[i];
		at += 4;
		if (at == max) {
			at = min;
		}
	}
	__sync_synchronize();
	fifo[kFifoNextCmd] = at;
	if (reserve) {
		fifo[kFifoReserved] = 0;
	}
	__sync_synchronize();
	if (__sync_bool_compare_and_swap(const_cast<uint32_t *>(&fifo[kFifoBusy]), 0u, 1u)) {
		writeReg(kRegSync, kSyncGeneric);
	}
	return true;
}

bool ReimsSvgaScanout::waitIdle() {
	writeReg(kRegSync, kSyncGeneric);
	for (uint32_t us = 0; us < kWaitUs; us += 10) {
		if (readReg(kRegBusy) == 0) {
			return true;
		}
		IODelay(10);
	}
	IOLog("ReimsSvga: the device stayed busy\n");
	return false;
}

// The mirror as one GMR: its pages are contiguous, so their numbers count up from its first.
bool ReimsSvgaScanout::defineGmr() {
	uint32_t define[] = {kCmdDefineGmr2, kGmrId, pages};
	if (!submit(define, 3)) {
		return false;
	}
	gmrDefined = true;
	uint32_t capacity = 5 + 2 * kRemapPages;
	uint32_t *remap = IONew(uint32_t, capacity);
	if (!remap) {
		return false;
	}
	bool ok = true;
	uint64_t firstPpn = mirror / kPage;
	for (uint32_t first = 0; ok && first < pages; first += kRemapPages) {
		uint32_t n = pages - first < kRemapPages ? pages - first : kRemapPages;
		remap[0] = kCmdRemapGmr2;
		remap[1] = kGmrId;
		remap[2] = kRemapPpn64;
		remap[3] = first;
		remap[4] = n;
		for (uint32_t i = 0; i < n; i++) {
			uint64_t ppn = firstPpn + first + i;
			remap[5 + 2 * i] = static_cast<uint32_t>(ppn);
			remap[6 + 2 * i] = static_cast<uint32_t>(ppn >> 32);
		}
		ok = submit(remap, 5 + 2 * n);
	}
	IODelete(remap, uint32_t, capacity);
	return ok && waitIdle();
}

// The console's screen, primary at the origin, its backing store in VRAM, at the frames' size.
bool ReimsSvgaScanout::defineScreen(uint32_t w, uint32_t h) {
	if (screenDefined) {
		uint32_t destroy[] = {kCmdDestroyScreen, kScreenId};
		if (!submit(destroy, 2)) {
			return false;
		}
		screenDefined = false;
	}
	uint32_t words[] = {kCmdDefineScreen,
	                    kScreenObjectBytes,
	                    kScreenId,
	                    kScreenHasRoot | kScreenIsPrimary,
	                    w,
	                    h,
	                    0,
	                    0,
	                    kGmrFramebuffer,
	                    0,
	                    w * 4,
	                    0};
	if (!submit(words, sizeof words / sizeof words[0])) {
		return false;
	}
	screenDefined = true;
	screenWidth = w;
	screenHeight = h;
	IOLog("ReimsSvga: screen %u is %ux%u\n", kScreenId, w, h);
	return waitIdle();
}

// Rows [top, bottom) of the frame at `offset` in the mirror onto the screen, then a fence.
bool ReimsSvgaScanout::blit(uint32_t offset, uint32_t stride, uint32_t top, uint32_t bottom) {
	fence = fence + 1 ? fence + 1 : 1;
	uint32_t words[] = {kCmdDefineGmrfb, kGmrId,       offset, stride, kFormatXrgb8888,
	                    kCmdBlitGmrfbToScreen, 0,      top,    0,      top,
	                    screenWidth,           bottom, kScreenId,
	                    kCmdFence,             fence};
	return submit(words, sizeof words / sizeof words[0]);
}

// One tick's work; the next tick's delay, or 0 to stop.
uint32_t ReimsSvgaScanout::step() {
	// The magic again at each beat, as the nub's heartbeat: a host that clears the page meanwhile
	// sees it back at the next tick.
	block[kBlockMagicWord] = kBlockMagic;
	__atomic_store_n(&block[kBlockBeat], ++beat, __ATOMIC_RELEASE);
	if (configured && cursorStep()) {
		idleTicks = 0;
	}
	if (inFlight) {
		// The device reads the frame's buffer until the blit's fence passes.
		if (!fencePassed()) {
			return kFenceTickMs;
		}
		inFlight = false;
		__atomic_store_n(&block[kBlockDone], blittedFrame, __ATOMIC_RELEASE);
	}
	uint32_t frame = __atomic_load_n(&block[kBlockFrame], __ATOMIC_ACQUIRE);
	if (frame == blittedFrame) {
		return ++idleTicks >= kIdleAfter ? kIdleTickMs : kTickMs;
	}
	idleTicks = 0;
	uint32_t w = block[kBlockWidth];
	uint32_t h = block[kBlockHeight];
	uint32_t stride = block[kBlockStride];
	uint32_t top = block[kBlockTop];
	uint32_t bottom = block[kBlockBottom];
	uint64_t bytes = (static_cast<uint64_t>(stride) * h + kPage - 1) & ~static_cast<uint64_t>(kPage - 1);
	uint64_t screenBytes = static_cast<uint64_t>(w) * 4 * h;
	if (w == 0 || h == 0 || w > kMaxSide || h > kMaxSide || stride < w * 4 || (stride & 3) ||
	    2 * bytes > mirrorLength - kCursorArea || screenBytes > vramBytes ||
	    (primaryBytes && screenBytes > primaryBytes)) {
		IOLog("ReimsSvga: frame %u of %ux%u, stride %u, does not fit: skipped\n", frame, w, h,
		      stride);
		blittedFrame = frame;
		anyBlitted = true;
		__atomic_store_n(&block[kBlockDone], frame, __ATOMIC_RELEASE);
		return kTickMs;
	}
	if (!configured) {
		if (!enable()) {
			IOLog("ReimsSvga: the SVGA device did not come up: stopping\n");
			return 0;
		}
		IOLog("ReimsSvga: the host's first frame is %u: the console shows the Reims display\n",
		      frame);
	}
	bool whole = !anyBlitted || frame != blittedFrame + 1 || top >= bottom || bottom > h;
	if (!screenDefined || w != screenWidth || h != screenHeight) {
		if (!defineScreen(w, h)) {
			IOLog("ReimsSvga: screen %ux%u not defined: stopping\n", w, h);
			return 0;
		}
		whole = true;
	}
	if (whole) {
		top = 0;
		bottom = h;
	}
	if (!blit(static_cast<uint32_t>((frame & 1) * bytes), stride, top, bottom)) {
		IOLog("ReimsSvga: frame %u not submitted: stopping\n", frame);
		return 0;
	}
	__atomic_store_n(&blittedFrame, frame, __ATOMIC_RELAXED);
	anyBlitted = true;
	if (++blits % 1000 == 0) {
		IOLog("ReimsSvga: %u blits, frame %u\n", blits, frame);
	}
	// The device often runs the FIFO as the submit's sync is written: report the frame done at once
	// where its fence passed already, so the host may write the next one.
	if (fencePassed()) {
		__atomic_store_n(&block[kBlockDone], frame, __ATOMIC_RELEASE);
		return kTickMs;
	}
	inFlight = true;
	return kFenceTickMs;
}

bool ReimsSvgaScanout::fencePassed() {
	return static_cast<int32_t>(fifo[kFifoFence] - fence) >= 0;
}

// The host's cursor, where it changed: its image as an alpha cursor, its hot spot's place and
// whether it shows through CURSOR4 (vmwgfx_cursor_plane.c). Whether it changed.
bool ReimsSvgaScanout::cursorStep() {
	bool changed = false;
	uint32_t image = __atomic_load_n(&block[kBlockCursorImage], __ATOMIC_ACQUIRE);
	if (image != cursorImage) {
		cursorImage = image;
		changed = true;
		uint32_t w = block[kBlockCursorWidth];
		uint32_t h = block[kBlockCursorHeight];
		uint32_t hx = block[kBlockCursorHotX];
		uint32_t hy = block[kBlockCursorHotY];
		if (w == 0 || h == 0 || w > kMaxCursorSide || h > kMaxCursorSide ||
		    w * h * 4 > kMaxCursorBytes || hx >= w || hy >= h) {
			IOLog("ReimsSvga: cursor image %u of %ux%u, hot spot (%u, %u), not taken\n", image, w,
			      h, hx, hy);
		} else {
			cursorCommand[0] = kCmdDefineAlphaCursor;
			cursorCommand[1] = 0;
			cursorCommand[2] = hx;
			cursorCommand[3] = hy;
			cursorCommand[4] = w;
			cursorCommand[5] = h;
			const volatile uint32_t *pixels = reinterpret_cast<const volatile uint32_t *>(
			    cursorSlots + (image & 1) * kCursorSlot);
			for (uint32_t i = 0; i < w * h; i++) {
				cursorCommand[6 + i] = pixels[i];
			}
			if (!submit(cursorCommand, 6 + w * h)) {
				IOLog("ReimsSvga: cursor image %u not submitted\n", image);
			} else if (cursorImages++ == 0) {
				IOLog("ReimsSvga: first cursor image %ux%u, hot spot (%u, %u)\n", w, h, hx, hy);
			}
		}
	}
	uint32_t move = __atomic_load_n(&block[kBlockCursorMove], __ATOMIC_ACQUIRE);
	if (move != cursorMove) {
		cursorMove = move;
		changed = true;
		if (caps2 & kCap2ExtraRegs) {
			writeReg(kRegCursor4X, block[kBlockCursorX]);
			writeReg(kRegCursor4Y, block[kBlockCursorY]);
			writeReg(kRegCursor4ScreenId, kAllScreens);
			writeReg(kRegCursor4On, block[kBlockCursorShown] ? kCursorShow : 0);
			writeReg(kRegCursor4Submit, 1);
		}
	}
	return changed;
}

void ReimsSvgaScanout::tick(OSObject *owner, IOTimerEventSource *sender) {
	ReimsSvgaScanout *self = OSDynamicCast(ReimsSvgaScanout, owner);
	if (!self || !self->block) {
		return;
	}
	self->stepAndRearm();
}

// One step now, on the work loop, and the timer set for the next; a step that stops leaves the
// timer off and the driver stopped (no pulse steps it again).
void ReimsSvgaScanout::stepAndRearm() {
	if (__atomic_load_n(&stopped, __ATOMIC_RELAXED)) {
		return;
	}
	if (uint32_t ms = step()) {
		timer->setTimeoutMS(ms);
	} else {
		__atomic_store_n(&stopped, true, __ATOMIC_RELAXED);
		timer->cancelTimeout();
	}
}

// The host of the in-process backend raises the bridge's vectors by pulsing the SVGA device's
// interrupt line, which it borrows: this driver takes none of the device's own interrupts (it
// leaves the device's IRQs masked and polls the FIFO's fence), so the line is free, and a pulse on
// it means only that the bridge has a vector to take. macOS gives this device a message-signalled
// interrupt where it can, else its legacy INTx line (index 0, shared through the I/O APIC);
// registering the handler is what unmasks the line, which is what lets the host deliver on it
// (host/reims-vmware-host/src/vmx.rs pulses either by the route's type). Best effort: the display
// works without it, the bridge's thread waking on its timer alone, so a device that offers no
// interrupt, or a failure to take it, only logs and leaves the timer to do the waking.
void ReimsSvgaScanout::armHostKick() {
	// A message-signalled interrupt if the device offers one (no sharing, no line to deassert), else
	// index 0, the INTx line macOS set up for it.
	int index = -1;
	bool messaged = false;
	for (int i = 0;; i++) {
		int type = 0;
		if (pci->getInterruptType(i, &type) != kIOReturnSuccess)
			break;
		if (type & (kIOInterruptTypePCIMessaged | kIOInterruptTypePCIMessagedX)) {
			index = i;
			messaged = true;
			break;
		}
		if (index < 0)
			index = i;
	}
	if (index < 0) {
		IOLog("ReimsSvga: the SVGA device offers no interrupt; the bridge's thread wakes on its timer "
		      "alone\n");
		return;
	}
	// A filter source: the filter wakes the bridge in primary-interrupt context and returns false, so
	// a shared INTx line is never disabled and the work-loop action never runs.
	hostIrq = IOFilterInterruptEventSource::filterInterruptEventSource(
	    this, &ReimsSvgaScanout::hostKickAction, &ReimsSvgaScanout::hostKickFilter, pci, index);
	if (!hostIrq || workLoop->addEventSource(hostIrq) != kIOReturnSuccess) {
		IOLog("ReimsSvga: the SVGA device's interrupt %d was not taken; the bridge's thread wakes on "
		      "its timer alone\n",
		      index);
		OSSafeReleaseNULL(hostIrq);
		return;
	}
	hostMessaged = messaged;
	hostIrq->enable();
	IOLog("ReimsSvga: the host's pulse comes on the SVGA device's %s interrupt %d, to wake the "
	      "bridge's thread at once%s\n",
	      messaged ? "message-signalled" : "INTx", index,
	      messaged ? " and blit a frame as the host publishes it" : "");
}

// In primary-interrupt context, as a pulse arrives: wake the bridge's thread first, before any
// bookkeeping, so it takes the host's vectors with the least delay (ReimsVmwarePci.cpp,
// reimsHostKick). The pulse carries no payload; the vectors are bits the host set in BAR 0's page,
// which the thread reads. The host also pulses as it publishes a frame: where the block names a
// frame this driver has not blitted and no blit is in flight, the filter claims the pulse, so the
// work-loop action steps at once rather than at the next tick. That is only on a message-signalled
// interrupt, which no other device shares; on INTx it returns false always, so a shared line is
// never disabled.
bool ReimsSvgaScanout::hostKickFilter(OSObject *owner, IOFilterInterruptEventSource *sender) {
	(void)sender;
	reimsHostKick();
	ReimsSvgaScanout *self = OSDynamicCast(ReimsSvgaScanout, owner);
	if (self) {
		const uint32_t n = __atomic_add_fetch(&self->hostInterrupts, 1u, __ATOMIC_RELAXED);
		// The first says the line works; a rare one after says it keeps working, without a line a pulse.
		if (n == 1 || n % 4096 == 0) {
			uint64_t ns = 0;
			absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
			IOLog("ReimsSvga: host pulse %u on the SVGA device's interrupt at %llu ms\n", n,
			      ns / 1000000);
		}
		// Racy reads, as a hint only: the action's step reads them again on the work loop.
		volatile uint32_t *b = self->block;
		if (self->hostMessaged && b && !__atomic_load_n(&self->stopped, __ATOMIC_RELAXED) &&
		    !__atomic_load_n(&self->inFlight, __ATOMIC_RELAXED) &&
		    __atomic_load_n(&b[kBlockFrame], __ATOMIC_ACQUIRE) !=
		        __atomic_load_n(&self->blittedFrame, __ATOMIC_RELAXED)) {
			return true;
		}
	}
	return false;
}

// On the work loop, after the filter claimed a pulse for a frame: step now (stepAndRearm).
void ReimsSvgaScanout::hostKickAction(OSObject *owner, IOInterruptEventSource *sender, int count) {
	(void)sender;
	(void)count;
	ReimsSvgaScanout *self = OSDynamicCast(ReimsSvgaScanout, owner);
	if (self && self->block && self->timer) {
		self->stepAndRearm();
	}
}

void ReimsSvgaScanout::teardown() {
	__atomic_store_n(&stopped, true, __ATOMIC_RELAXED);
	// The interrupt before the timer: its action steps and sets the timer. Removing a source closes
	// the work loop's gate, so an action under way ends first.
	if (hostIrq) {
		hostIrq->disable();
		if (workLoop) {
			workLoop->removeEventSource(hostIrq);
		}
		hostIrq->release();
		hostIrq = nullptr;
	}
	if (timer) {
		timer->cancelTimeout();
		if (workLoop) {
			workLoop->removeEventSource(timer);
		}
		timer->release();
		timer = nullptr;
	}
	if (workLoop) {
		workLoop->release();
		workLoop = nullptr;
	}
	// The host stops writing the mirror once the magic goes.
	if (block) {
		__atomic_store_n(&block[kBlockMagicWord], 0u, __ATOMIC_RELEASE);
		block = nullptr;
	}
	OSSafeReleaseNULL(mailboxMap);
	OSSafeReleaseNULL(mailboxMemory);
	cursorSlots = nullptr;
	OSSafeReleaseNULL(cursorMap);
	OSSafeReleaseNULL(cursorMemory);
	if (cursorCommand) {
		IODelete(cursorCommand, uint32_t, kCursorCommandWords);
		cursorCommand = nullptr;
	}
	if (configured && fifo) {
		if (screenDefined) {
			uint32_t destroy[] = {kCmdDestroyScreen, kScreenId};
			submit(destroy, 2);
			screenDefined = false;
		}
		if (gmrDefined) {
			uint32_t undefine[] = {kCmdDefineGmr2, kGmrId, 0};
			submit(undefine, 3);
			gmrDefined = false;
		}
		if (caps2 & kCap2ExtraRegs) {
			writeReg(kRegCursor4On, 0);
			writeReg(kRegCursor4Submit, 1);
		}
		waitIdle();
		writeReg(kRegConfigDone, savedConfigDone);
		writeReg(kRegEnable, savedEnable);
		writeReg(kRegTraces, savedTraces);
	}
	configured = false;
	if (fifoMap) {
		fifoMap->release();
		fifoMap = nullptr;
		fifo = nullptr;
	}
	if (savedClassCode) {
		pci->setProperty("class-code", savedClassCode);
		OSSafeReleaseNULL(savedClassCode);
	}
	if (opened) {
		pci->close(this);
		opened = false;
	}
}
