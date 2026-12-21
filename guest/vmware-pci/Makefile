# ReimsVmwarePci.kext: the reims-graphics device's PCI function as a VMware guest finds it
# (ReimsVmwarePci.hpp). Builds on the guest with the Command Line Tools' clang and the macOS
# SDK's Kernel.framework; OpenCore injects it (Kernel > Add) before Graft's set.
#
#   make        build/ReimsVmwarePci.kext
#   make check  its undefined symbols and the libraries kmutil resolves them from

SDK     ?= $(shell xcrun --sdk macosx --show-sdk-path)
KERNEL   = $(SDK)/System/Library/Frameworks/Kernel.framework/Headers
FORK    ?= ../../reims-vgpu
OUT      = build/ReimsVmwarePci.kext/Contents
BIN      = $(OUT)/MacOS/ReimsVmwarePci
ARCH     = -arch x86_64 -isysroot $(SDK) -mmacosx-version-min=11.0
FLAGS    = $(ARCH) -mkernel -nostdinc -isystem $(KERNEL) -I$(FORK)/guest/kext/src -DKERNEL \
	-Os -Wall -Wextra -Werror -Wno-unused-parameter -Wno-deprecated-declarations

.PHONY: all check clean
all: $(BIN) $(OUT)/Info.plist

build/ReimsVmwarePci.o: ReimsVmwarePci.cpp ReimsVmwarePci.hpp $(FORK)/guest/kext/src/RgfxRegisterMailbox.hpp Makefile
	@mkdir -p build
	xcrun clang++ $(FLAGS) -std=c++17 -fapple-kext -fno-rtti -fno-exceptions -c $< -o $@

build/kmod_info.o: kmod_info.c Makefile
	@mkdir -p build
	xcrun clang $(FLAGS) -std=c11 -c $< -o $@

$(BIN): build/ReimsVmwarePci.o build/kmod_info.o
	@mkdir -p $(@D)
	xcrun clang++ $(ARCH) -nostdlib -Wl,-kext $^ -lkmodc++ -lkmod -lcc_kext -o $@

$(OUT)/Info.plist: Info.plist
	plutil -lint $<
	@mkdir -p $(@D)
	cp $< $@

check: all
	xcrun nm -u $(BIN)
	kmutil libraries --bundle-path build/ReimsVmwarePci.kext

clean:
	rm -rf build
