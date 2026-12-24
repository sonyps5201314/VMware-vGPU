/*
 * ReimsSvgaScanout: the Reims display on VMware's own console, through the SVGA II device VMware
 * gives every guest (PCI 15ad:0405).
 *
 * VMware's console shows what the guest's SVGA device scans out. VMware Tools' driver, VMwareGfx,
 * drives that device as a legacy framebuffer WindowServer draws into, a display of its own; the
 * Reims display, where WindowServer composites on the host's GPU, is one the console never shows.
 * This driver takes the SVGA device instead, in VMwareGfx's match category under a higher probe
 * score, and drives it as a Screen Object 2 device: one screen, the console's, whose pixels the
 * device copies from a GMR over guest RAM (SVGA_CMD_BLIT_GMRFB_TO_SCREEN), as Linux's display
 * unit for screen objects does (drivers/gpu/drm/vmwgfx/vmwgfx_scrn.c). It uses the legacy FIFO
 * alone and never writes the command-buffer registers.
 *
 * Once WindowServer presents on the host's GPU, the Reims display's frames live in the host's
 * memory alone. The host program reads each one back and writes it into the mirror: guest RAM
 * OpenCore's UEFI > ReservedMemory keeps below BAR 0's page (ReimsSvgaMirror and
 * ReimsSvgaMirrorLength in Info.plist), two buffers in turn. It publishes each frame in a block
 * of BAR 0's page (host/reims-vmware-host/src/svga.rs says the block's words): the frame's
 * number, its size and the rows it changed. The whole mirror is one GMR; at each tick this
 * driver blits the newest frame's changed rows (the whole screen where it skipped a frame) and
 * tells the host which frame it finished once the blit's fence passes, after which the host may
 * write the other buffer. The screen takes the frame's size, so VMware's window follows the Reims
 * display's mode. The driver writes its magic into the block only after it checks that the boot's
 * memory map reserves the mirror, and the host writes nothing there without it.
 *
 * The frames hold no cursor: the host's library draws the hardware cursor apart, and gives the
 * host its image, its place and whether it shows. The host writes the image into one of two
 * slots at the mirror's end and the rest into the block; at each tick this driver hands a new
 * image to the device as an alpha cursor (SVGA_CMD_DEFINE_ALPHA_CURSOR) and a move through the
 * CURSOR4 registers, as Linux's cursor plane does (vmwgfx_cursor_plane.c), so VMware's window
 * shows the guest's pointer.
 *
 * It takes the device only for a host that serves the boot's Reims device: probe() waits up to
 * 4 s, once a boot, for ReimsVmwareBridge to see one (hostServed), and declines without one, or
 * under the boot argument reimssvga=0, so that VMwareGfx drives the device as before and the
 * console shows its framebuffer. It touches the SVGA device only at the host's first frame, so
 * until then the console shows the firmware's framebuffer.
 *
 * While it holds the device, the device's class-code property names another class than a display
 * controller (hideFromWrangler). AppleGPUWrangler counts every PCI device of the display class as
 * a GPU, and WindowServer waits at startup, up to 60 s, for each one to be published; the SVGA
 * device, with no framebuffer, accelerator or device control under this driver, never was.
 */

#ifndef REIMS_SVGA_SCANOUT_HPP
#define REIMS_SVGA_SCANOUT_HPP

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pci/IOPCIDevice.h>

class ReimsSvgaScanout : public IOService {
	OSDeclareDefaultStructors(ReimsSvgaScanout)

public:
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;

private:
	bool number(const char *key, uint64_t *value);
	uint32_t readReg(uint32_t index);
	void writeReg(uint32_t index, uint32_t value);
	bool checkDevice();
	bool enable();
	bool submit(const uint32_t *words, uint32_t count);
	bool waitIdle();
	bool defineGmr();
	bool defineScreen(uint32_t w, uint32_t h);
	bool blit(uint32_t offset, uint32_t stride, uint32_t top, uint32_t bottom);
	uint32_t step();
	void stepAndRearm();
	bool fencePassed();
	bool cursorStep();
	static void tick(OSObject *owner, IOTimerEventSource *timer);
	// Takes the SVGA device's interrupt, so the host's pulse on that line wakes the bridge's thread
	// at once; a no-op where the device offers none (armHostKick logs it). The filter does the wake
	// in primary-interrupt context. On a message-signalled interrupt it also claims a pulse that
	// comes with a frame to blit, and the action steps at once; on INTx it claims nothing (returns
	// false), so a shared line is not disabled, and the action is never run.
	void armHostKick();
	static bool hostKickFilter(OSObject *owner, IOFilterInterruptEventSource *sender);
	static void hostKickAction(OSObject *owner, IOInterruptEventSource *sender, int count);
	void hideFromWrangler();
	void teardown();

	IOPCIDevice *pci;
	bool opened;
	// The device's class-code property before hideFromWrangler, put back at stop.
	OSObject *savedClassCode;
	// SVGA's index and value ports (BAR 0, an I/O BAR): the value port is the next one.
	uint16_t port;
	IOMemoryMap *fifoMap;
	volatile uint32_t *fifo;
	uint32_t fifoBytes;
	bool reserve;
	uint32_t caps;
	uint32_t caps2;
	uint32_t vramBytes;
	uint32_t primaryBytes;
	uint32_t gmrMaxIds;
	uint32_t gmrMaxPages;
	// What the device held before, restored at stop.
	uint32_t savedEnable;
	uint32_t savedConfigDone;
	uint32_t savedTraces;
	bool configured;

	// BAR 0's page of the reims-graphics device, and its SVGA block.
	IOMemoryDescriptor *mailboxMemory;
	IOMemoryMap *mailboxMap;
	volatile uint32_t *block;
	// The mirror, guest physical, and its pages: the GMR.
	uint64_t mirror;
	uint64_t mirrorLength;
	uint32_t pages;
	bool gmrDefined;
	bool screenDefined;
	uint32_t screenWidth;
	uint32_t screenHeight;

	uint32_t beat;
	uint32_t fence;
	// The frame last blitted, and whether its fence is still to pass.
	uint32_t blittedFrame;
	bool anyBlitted;
	bool inFlight;
	uint32_t blits;
	uint32_t idleTicks;
	// A step stopped the driver (the SVGA device did not come up, or a frame could not be sent).
	bool stopped;

	// The mirror's two cursor slots, the cursor image and position last taken, and the
	// DEFINE_ALPHA_CURSOR command a change is copied into.
	static constexpr uint32_t kCursorCommandWords = 6 + 40 * 1024 / 4;
	IOMemoryDescriptor *cursorMemory;
	IOMemoryMap *cursorMap;
	const volatile uint8_t *cursorSlots;
	uint32_t *cursorCommand;
	uint32_t cursorImage;
	uint32_t cursorMove;
	uint32_t cursorImages;

	IOWorkLoop *workLoop;
	IOTimerEventSource *timer;
	// The SVGA device's interrupt, the line the in-process backend's host pulses to wake the
	// bridge's thread; null where the device offers none, and the thread wakes on its timer alone.
	// hostInterrupts counts the pulses taken, for the record.
	IOFilterInterruptEventSource *hostIrq;
	uint32_t hostInterrupts;
	// hostIrq is a message-signalled interrupt (no other device shares it).
	bool hostMessaged;
};

#endif /* REIMS_SVGA_SCANOUT_HPP */
