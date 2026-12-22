/*
 * ReimsSvgaScanout: see ReimsSvgaScanout.hpp.
 */

#include "ReimsSvgaScanout.hpp"

#include <IOKit/IOLib.h>
#include <architecture/i386/pio.h>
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
constexpr uint32_t kFormatXrgb8888 = 32 | (24 << 8);
// The pages one REMAP_GMR2 takes at most, as Linux sends them (vmwgfx_gmr.c).
constexpr uint32_t kRemapPages = 3968;
constexpr uint32_t kPage = 4096;

constexpr uint32_t kGmrId = 0;
constexpr uint32_t kScreenId = 0;
constexpr uint32_t kTickMs = 100;
constexpr uint32_t kBarWidth = 32;
constexpr uint32_t kBarStep = 24;
constexpr uint32_t kWaitUs = 1000000;
constexpr uint32_t kMaxSide = 8192;

uint32_t bootArg(const char *name, uint32_t fallback) {
	uint32_t value = 0;
	return PE_parse_boot_argn(name, &value, sizeof value) ? value : fallback;
}

uint32_t gradient(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
	return 0xff000000u | ((x * 255 / w) << 16) | ((y * 255 / h) << 8) | 0x40;
}

} // namespace

OSDefineMetaClassAndStructors(ReimsSvgaScanout, IOService)

IOService *ReimsSvgaScanout::probe(IOService *provider, SInt32 *score) {
	if (bootArg("reimssvga", 0) == 0) {
		return nullptr;
	}
	return IOService::probe(provider, score);
}

bool ReimsSvgaScanout::start(IOService *provider) {
	if (!IOService::start(provider)) {
		return false;
	}
	pci = OSDynamicCast(IOPCIDevice, provider);
	width = bootArg("reimssvgaw", 1920) & ~15u;
	height = bootArg("reimssvgah", 1080) & ~1u;
	if (!pci || width == 0 || height == 0 || width > kMaxSide || height > kMaxSide) {
		IOLog("ReimsSvga: no PCI device or a screen of %ux%u: not starting\n", width, height);
		return false;
	}
	if (!pci->open(this)) {
		IOLog("ReimsSvga: the SVGA device is open elsewhere: not starting\n");
		return false;
	}
	opened = true;
	pci->setIOEnable(true);
	pci->setMemoryEnable(true);
	pci->setBusMasterEnable(true);
	if (!bringUp() || !defineGmr() || !defineScreen()) {
		teardown();
		return false;
	}
	draw();
	if (!blit()) {
		teardown();
		return false;
	}
	workLoop = IOWorkLoop::workLoop();
	timer = IOTimerEventSource::timerEventSource(this, &ReimsSvgaScanout::tick);
	if (!workLoop || !timer || workLoop->addEventSource(timer) != kIOReturnSuccess) {
		IOLog("ReimsSvga: no work loop or timer: not starting\n");
		teardown();
		return false;
	}
	timer->setTimeoutMS(kTickMs);
	registerService();
	IOLog("ReimsSvga: screen %u is %ux%u, blitted from GMR %u (%u pages) every %u ms\n", kScreenId,
	      width, height, kGmrId, pages, kTickMs);
	return true;
}

void ReimsSvgaScanout::stop(IOService *provider) {
	teardown();
	IOService::stop(provider);
}

uint32_t ReimsSvgaScanout::readReg(uint32_t index) {
	outl(port, index);
	return inl(port + 1);
}

void ReimsSvgaScanout::writeReg(uint32_t index, uint32_t value) {
	outl(port, index);
	outl(port + 1, value);
}

// The device as vmwgfx_drv.c and vmwgfx_cmd.c bring it up: the version, the capabilities, then
// the FIFO, enabled but hidden until a screen is defined.
bool ReimsSvgaScanout::bringUp() {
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
	uint32_t vram = readReg(kRegVramSize);
	uint32_t primary = readReg(kRegMaxPrimaryMem);
	uint64_t screenBytes = static_cast<uint64_t>(width) * 4 * height;
	if (screenBytes > vram || (primary && screenBytes > primary)) {
		IOLog("ReimsSvga: a %ux%u screen does not fit VRAM %u or primary memory %u\n", width,
		      height, vram, primary);
		return false;
	}
	fifoMap = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
	if (!fifoMap || fifoMap->getLength() < fifoBytes || fifoBytes < 2 * kPage) {
		IOLog("ReimsSvga: the FIFO (%u bytes) is not mapped\n", fifoBytes);
		return false;
	}
	fifo = reinterpret_cast<volatile uint32_t *>(fifoMap->getVirtualAddress());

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
	uint32_t fifoCaps = fifo[kFifoCapabilities];
	reserve = (fifoCaps & kFifoCapReserve) != 0;
	writeReg(kRegEnable, kEnable);
	// No hardware cursor: WindowServer draws the pointer into the frame.
	if (caps2 & kCap2ExtraRegs) {
		writeReg(kRegCursor4On, 0);
		writeReg(kRegCursor4Submit, 1);
	}
	IOLog("ReimsSvga: port 0x%x, caps 0x%08x caps2 0x%08x, FIFO %u bytes (caps 0x%08x), VRAM %u, "
	      "GMR ids %u pages %u\n",
	      port, caps, caps2, fifoBytes, fifoCaps, vram, gmrMaxIds, gmrMaxPages);
	return true;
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

// The screen's pixels: a wired buffer of the driver's own, its pages a GMR the device reads.
bool ReimsSvgaScanout::defineGmr() {
	pitch = width * 4;
	pages = static_cast<uint32_t>((static_cast<uint64_t>(pitch) * height + kPage - 1) / kPage);
	if (gmrMaxIds <= kGmrId || (gmrMaxPages && pages > gmrMaxPages)) {
		IOLog("ReimsSvga: %u pages exceed the GMRs (%u ids, %u pages)\n", pages, gmrMaxIds,
		      gmrMaxPages);
		return false;
	}
	image = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut,
	                                              static_cast<vm_size_t>(pages) * kPage, kPage);
	if (!image || image->prepare() != kIOReturnSuccess) {
		IOLog("ReimsSvga: no %u pages for the screen\n", pages);
		return false;
	}
	imagePrepared = true;
	pixels = static_cast<uint32_t *>(image->getBytesNoCopy());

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
	for (uint32_t first = 0; ok && first < pages; first += kRemapPages) {
		uint32_t n = pages - first < kRemapPages ? pages - first : kRemapPages;
		remap[0] = kCmdRemapGmr2;
		remap[1] = kGmrId;
		remap[2] = kRemapPpn64;
		remap[3] = first;
		remap[4] = n;
		for (uint32_t i = 0; ok && i < n; i++) {
			IOByteCount length = 0;
			addr64_t physical = image->getPhysicalSegment(
			    static_cast<IOByteCount>(first + i) * kPage, &length, kIOMemoryMapperNone);
			if (!physical) {
				IOLog("ReimsSvga: page %u of the screen has no address\n", first + i);
				ok = false;
				break;
			}
			uint64_t ppn = physical / kPage;
			remap[5 + 2 * i] = static_cast<uint32_t>(ppn);
			remap[6 + 2 * i] = static_cast<uint32_t>(ppn >> 32);
		}
		ok = ok && submit(remap, 5 + 2 * n);
	}
	IODelete(remap, uint32_t, capacity);
	return ok && waitIdle();
}

// The console's screen, primary at the origin, its backing store at the start of VRAM.
bool ReimsSvgaScanout::defineScreen() {
	uint32_t words[] = {kCmdDefineScreen,
	                    kScreenObjectBytes,
	                    kScreenId,
	                    kScreenHasRoot | kScreenIsPrimary,
	                    width,
	                    height,
	                    0,
	                    0,
	                    kGmrFramebuffer,
	                    0,
	                    pitch,
	                    0};
	if (!submit(words, sizeof words / sizeof words[0])) {
		return false;
	}
	screenDefined = true;
	return waitIdle();
}

// The whole buffer onto the screen, then a fence the next draw waits out.
bool ReimsSvgaScanout::blit() {
	fence = fence + 1 ? fence + 1 : 1;
	uint32_t words[] = {kCmdDefineGmrfb, kGmrId, 0, pitch, kFormatXrgb8888,
	                    kCmdBlitGmrfbToScreen, 0, 0, 0, 0, width, height, kScreenId,
	                    kCmdFence, fence};
	return submit(words, sizeof words / sizeof words[0]);
}

// The test pattern: a gradient under a white bar that moves right a step a frame.
void ReimsSvgaScanout::draw() {
	uint32_t stride = pitch / 4;
	if (frame == 0) {
		for (uint32_t y = 0; y < height; y++) {
			for (uint32_t x = 0; x < width; x++) {
				pixels[y * stride + x] = gradient(x, y, width, height);
			}
		}
	} else {
		for (uint32_t y = 0; y < height; y++) {
			for (uint32_t x = barX; x < barX + kBarWidth && x < width; x++) {
				pixels[y * stride + x] = gradient(x, y, width, height);
			}
		}
		barX = (barX + kBarStep) % width;
	}
	for (uint32_t y = 0; y < height; y++) {
		for (uint32_t x = barX; x < barX + kBarWidth && x < width; x++) {
			pixels[y * stride + x] = 0xffffffffu;
		}
	}
}

void ReimsSvgaScanout::tick(OSObject *owner, IOTimerEventSource *sender) {
	ReimsSvgaScanout *self = OSDynamicCast(ReimsSvgaScanout, owner);
	if (!self || !self->fifo) {
		return;
	}
	// The device reads the buffer until the last blit's fence passes.
	if (static_cast<int32_t>(self->fifo[kFifoFence] - self->fence) >= 0) {
		self->frame++;
		self->draw();
		if (!self->blit()) {
			IOLog("ReimsSvga: blit %u not submitted: stopping\n", self->frame);
			return;
		}
		if (self->frame % 100 == 0) {
			IOLog("ReimsSvga: %u blits, fence %u\n", self->frame, self->fence);
		}
	}
	sender->setTimeoutMS(kTickMs);
}

void ReimsSvgaScanout::teardown() {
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
	if (image) {
		if (imagePrepared) {
			image->complete();
			imagePrepared = false;
		}
		image->release();
		image = nullptr;
		pixels = nullptr;
	}
	if (opened) {
		pci->close(this);
		opened = false;
	}
}
