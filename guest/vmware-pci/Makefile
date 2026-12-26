# ReimsVmwarePci.kext: the reims-graphics device's PCI function as a VMware guest finds it
# (ReimsVmwarePci.hpp), and, while a host serves that device, the SVGA device that shows its
# screen on VMware's console (ReimsSvgaScanout.hpp). Builds on the guest with the Command Line
# Tools' clang and the macOS SDK's Kernel.framework; OpenCore injects it (Kernel > Add) after
# Graft, whose interface it links against (ReimsVmPresent.cpp), and before the rest of Graft's set.
#
#   make        build/ReimsVmwarePci.kext
#   make check  the libraries kmutil resolves its symbols from, and that the kernel defines
#               each one IOPCIFamily does not

SDK     ?= $(shell xcrun --sdk macosx --show-sdk-path)
KERNEL   = $(SDK)/System/Library/Frameworks/Kernel.framework/Headers
FORK    ?= ../../reims-vgpu
OUT      = build/ReimsVmwarePci.kext/Contents
BIN      = $(OUT)/MacOS/ReimsVmwarePci
ARCH     = -arch x86_64 -isysroot $(SDK) -mmacosx-version-min=11.0
FLAGS    = $(ARCH) -mkernel -nostdinc -isystem $(KERNEL) -I$(FORK)/guest/kext/src -DKERNEL \
	-I$(FORK)/guest/graft/sdk/include -I$(FORK)/guest/rgfxgate/src \
	-Os -Wall -Wextra -Werror -Wno-unused-parameter -Wno-deprecated-declarations

.PHONY: all check clean
all: $(BIN) $(OUT)/Info.plist

build/ReimsVmwarePci.o: ReimsVmwarePci.cpp Makefile
	@mkdir -p build
	xcrun clang++ $(FLAGS) -std=c++17 -fapple-kext -fno-rtti -fno-exceptions -MMD -MP -c $< -o $@

build/ReimsSvgaScanout.o: ReimsSvgaScanout.cpp Makefile
	@mkdir -p build
	xcrun clang++ $(FLAGS) -std=c++17 -fapple-kext -fno-rtti -fno-exceptions -MMD -MP -c $< -o $@

build/ReimsVmPresent.o: ReimsVmPresent.cpp Makefile
	@mkdir -p build
	xcrun clang++ $(FLAGS) -std=c++17 -fapple-kext -fno-rtti -fno-exceptions -MMD -MP -c $< -o $@

build/kmod_info.o: kmod_info.c Makefile
	@mkdir -p build
	xcrun clang $(FLAGS) -std=c11 -MMD -MP -c $< -o $@

$(BIN): build/ReimsVmwarePci.o build/ReimsSvgaScanout.o build/ReimsVmPresent.o build/kmod_info.o
	@mkdir -p $(@D)
	xcrun clang++ $(ARCH) -nostdlib -Wl,-kext $^ -lkmodc++ -lkmod -lcc_kext -o $@

$(OUT)/Info.plist: Info.plist
	plutil -lint $<
	@mkdir -p $(@D)
	cp $< $@

# kmutil resolves against the KPI symbol sets, which still list symbols the kernel no longer
# defines (IODeviceMemory::metaClass): OpenCore's link leaves such a symbol's pointer wild.
check: all
	kmutil libraries --bundle-path build/ReimsVmwarePci.kext
	@xcrun nm -gU /System/Library/Kernels/kernel | awk '{ print $$3 }' | sort -u > build/kernel.syms
	@xcrun nm -u $(BIN) | sort -u | comm -23 - build/kernel.syms | grep -v -e IOPCI -e _graft_ > build/missing.syms; \
	if [ -s build/missing.syms ]; then echo 'the kernel does not define:'; cat build/missing.syms; exit 1; fi; \
	echo 'every symbol is the kernel'"'"'s, IOPCIFamily'"'"'s or Graft'"'"'s'

clean:
	rm -rf build

# Header dependencies come from the compiler (-MMD -MP into build/*.d): a changed header rebuilds only its users.
-include $(wildcard build/*.d)
