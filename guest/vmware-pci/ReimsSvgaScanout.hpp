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
 * Stage 1, a probe: the GMR is a buffer of the driver's own holding a moving test pattern, to
 * show that the console takes the screen's size and follows the blits. It runs only under the
 * boot argument reimssvga=1 (reimssvgaw= and reimssvgah= set the screen's size, 1920x1080
 * otherwise); without it probe() declines and VMwareGfx drives the device as before.
 */

#ifndef REIMS_SVGA_SCANOUT_HPP
#define REIMS_SVGA_SCANOUT_HPP

#include <IOKit/IOBufferMemoryDescriptor.h>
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
	uint32_t readReg(uint32_t index);
	void writeReg(uint32_t index, uint32_t value);
	bool bringUp();
	bool submit(const uint32_t *words, uint32_t count);
	bool waitIdle();
	bool defineGmr();
	bool defineScreen();
	bool blit();
	void draw();
	static void tick(OSObject *owner, IOTimerEventSource *timer);
	void teardown();

	IOPCIDevice *pci;
	bool opened;
	// SVGA's index and value ports (BAR 0, an I/O BAR): the value port is the next one.
	uint16_t port;
	IOMemoryMap *fifoMap;
	volatile uint32_t *fifo;
	uint32_t fifoBytes;
	bool reserve;
	uint32_t caps;
	uint32_t caps2;
	uint32_t gmrMaxIds;
	uint32_t gmrMaxPages;
	// What the device held before, restored at stop.
	uint32_t savedEnable;
	uint32_t savedConfigDone;
	uint32_t savedTraces;
	bool configured;

	IOBufferMemoryDescriptor *image;
	bool imagePrepared;
	uint32_t *pixels;
	uint32_t width;
	uint32_t height;
	uint32_t pitch;
	uint32_t pages;
	bool gmrDefined;
	bool screenDefined;
	uint32_t fence;
	uint32_t frame;
	uint32_t barX;

	IOWorkLoop *workLoop;
	IOTimerEventSource *timer;
};

#endif /* REIMS_SVGA_SCANOUT_HPP */
