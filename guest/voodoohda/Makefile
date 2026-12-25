# VoodooHDA.kext for the VMware HD Audio controller (HDEF, pci15ad,1977) in a macOS 26 guest, which
# no longer has AppleHDA. The source is our fork in VoodooHDA/ (branch vmware-port on upstream
# CloverHackyColor/VoodooHDA tag Release368, commit 8c7e8e2; scripts/bootstrap.ps1 has the lock).
# This builds it with the Command Line Tools' clang and the macOS SDK's Kernel.framework, without its
# Xcode project or MacKernelSDK. IOAudioFamily is not in the boot kernel collection, so OpenCore
# cannot inject it: it goes in /Library/Extensions (the auxiliary collection) and has to be approved
# once per build.
#
#   make SRC=<checkout>/tranc   build/VoodooHDA.kext, ad-hoc signed
#
# scripts/guest-voodoohda.sh copies the fork's tranc/ to the guest, builds and installs it; the build
# then has to be approved (scripts/guest-kext-approve.py VoodooHDA) and the guest restarted.
#
# The personality differs from upstream's in three ways:
#   - it matches any HD Audio controller by PCI class instead of the ACPI name HDAS (VMware's is HDEF);
#   - BufferBlocks 128: the 256 KiB buffer is 128 BDL entries of 2 KiB (upstream's 8 of 32 KiB).
#     VMware moves the DMA a period at a time, one BDL entry when that fits sound.maxPeriodSizeMS
#     (whole milliseconds, 50 unless the .vmx lowers it; 2 KiB is 5.33 ms at 48 kHz and 8 bytes a
#     frame, which still fits 5), and it pads the period that runs past the end of the buffer with
#     silence; with periods that tile the buffer there is none left over;
#   - SampleOffset is 512 frames (upstream's fixed 64): Core Audio's safety offset has to cover a
#     period or the samples a step reads past what it wrote play stale.
# Boot-args override these without a rebuild: voodoohda-buffer-blocks=<entries>,
# voodoohda-sample-offset=<frames>, voodoohda-sample-latency=<frames>, voodoohda-clock-stable=0|1.

SDK     ?= $(shell xcrun --sdk macosx --show-sdk-path)
KERNEL   = $(SDK)/System/Library/Frameworks/Kernel.framework/Headers
SRC     ?= src/tranc
VERSION  = 3.6.8
KEXT     = build/VoodooHDA.kext
OUT      = $(KEXT)/Contents
BIN      = $(OUT)/MacOS/VoodooHDA
PLIST    = $(OUT)/Info.plist
ARCH     = -arch x86_64 -isysroot $(SDK) -mmacosx-version-min=10.13
FLAGS    = $(ARCH) -mkernel -nostdinc -isystem $(KERNEL) -I$(SRC) -DKERNEL -O3 -w
CXXFLAGS = $(FLAGS) -std=gnu++17 -fapple-kext -fno-rtti -fno-exceptions
SOURCES  = AppleALCPinConfigs AppleAudioClip PCMBlitterLib PCMBlitterLibX86 Parser TigerAdditionals \
	VoodooHDADevice VoodooHDAEngine VoodooHDAFramebufferNotifier VoodooHDAUserClient
OBJS     = $(SOURCES:%=build/%.o) build/Tables.o build/kmod_info.o
PB       = /usr/libexec/PlistBuddy
PERS     = :IOKitPersonalities:VoodooHDA

.PHONY: all clean
all: $(KEXT)/Contents/_CodeSignature/CodeResources

build/%.o: $(SRC)/%.cpp Makefile
	@mkdir -p build
	xcrun clang++ $(CXXFLAGS) -MMD -MP -c $< -o $@

build/Tables.o: $(SRC)/Tables.c Makefile
	@mkdir -p build
	xcrun clang $(FLAGS) -std=gnu11 -MMD -MP -c $< -o $@

build/kmod_info.o: kmod_info.c Makefile
	@mkdir -p build
	xcrun clang $(FLAGS) -std=c11 -MMD -MP -c $< -o $@

$(BIN): $(OBJS)
	@mkdir -p $(@D)
	xcrun clang++ $(ARCH) -nostdlib -Wl,-kext $^ -lkmodc++ -lkmod -lcc_kext -o $@

$(PLIST): $(SRC)/Info.plist Makefile
	@mkdir -p $(@D)
	sed -e 's/$${EXECUTABLE_NAME}/VoodooHDA/' -e 's/$${PRODUCT_NAME}/VoodooHDA/' \
	    -e 's/$$(PRODUCT_BUNDLE_IDENTIFIER)/org.voodoo.driver.VoodooHDA/' \
	    -e 's/$$(MARKETING_VERSION)/$(VERSION)/' -e 's/$$(CURRENT_PROJECT_VERSION)/$(VERSION)/' $< > $@
	$(PB) -c 'Delete $(PERS):IONameMatch' $@
	$(PB) -c 'Add $(PERS):IOPCIClassMatch string 0x04000000&0xfffc0000' $@
	$(PB) -c 'Add $(PERS):SampleOffset integer 512' $@
	$(PB) -c 'Add $(PERS):BufferBlocks integer 128' $@
	plutil -lint $@
	@! grep -n '\$$[({]' $@

$(KEXT)/Contents/_CodeSignature/CodeResources: $(BIN) $(PLIST)
	codesign -f -s - $(KEXT)
	codesign -v --strict $(KEXT)

clean:
	rm -rf build

# Header dependencies come from the compiler (-MMD -MP into build/*.d): a changed header rebuilds only its users.
-include $(wildcard build/*.d)
