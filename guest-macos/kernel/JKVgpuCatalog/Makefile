SDK := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-path)
VERSION := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-version)
OUT := build/JKVgpuCatalog.kext/Contents
BIN := $(OUT)/MacOS/JKVgpuCatalog
ARCH := -arch x86_64 -mmacosx-version-min=$(VERSION) -isysroot "$(SDK)"
REIMS := ../../../reims-vgpu/guest/kext/src
WIRE := ../../../reims-vgpu/crates/reims-vgpu-graphics/include
VPATH := ../JKVgpuBridge:../JKVgpuMetal:$(REIMS):$(WIRE)
PIPE := Catalog.h DisplayOutput.hpp Pipe.hpp PostGamma.hpp RgfxPipeColor.hpp reims_graphics_wire.h RgfxPipeTransactions.hpp RgfxPipeNotifications.hpp RgfxSurfacePlace.hpp
CONTROL := DeviceControl.hpp AppleGraphicsDeviceControl.hpp RgfxAgdcDisplays.hpp BootChannel.hpp BootOwner.hpp Query.hpp RgfxIOGPUReplies.hpp
KFLAGS := $(ARCH) -I../JKVgpuBridge -I../JKVgpuMetal -mkernel -DKERNEL -nostdinc -isystem "$(SDK)/System/Library/Frameworks/Kernel.framework/Headers" \
	-Os -Wall -Wextra -Werror -Wno-deprecated-declarations

.PHONY: all check
all: $(BIN) $(OUT)/Info.plist

build/Catalog.o: Catalog.cpp Catalog.h Surface.hpp MetalNode.h Window.h Makefile $(PIPE) $(CONTROL)
	@mkdir -p build
	xcrun clang++ $(KFLAGS) -I$(REIMS) -I$(WIRE) -std=c++17 -fapple-kext -fno-exceptions -fno-rtti -c $< -o $@

build/Module.o: Module.c Makefile
	@mkdir -p build
	xcrun clang $(KFLAGS) -std=c11 -c $< -o $@

$(BIN): build/Catalog.o build/Module.o
	@mkdir -p $(@D)
	xcrun clang++ $(ARCH) -nostdlib -Wl,-kext $^ -lkmodc++ -lkmod -o $@

$(OUT)/Info.plist: Info.plist
	plutil -lint $<
	@mkdir -p $(@D)
	cp $< $@

build/pipe-check: PipeCheck.cpp $(PIPE) $(CONTROL)
	@mkdir -p build
	xcrun clang++ $(ARCH) -I$(REIMS) -I$(WIRE) -Wall -Wextra -Werror -std=c++17 $< -o $@

check: all build/pipe-check
	build/pipe-check
	file $(BIN)
	xcrun nm -g $(BIN) | grep -E ' (_kmod_info|__realmain|__antimain)$$'
	kmutil libraries --bundle-path build/JKVgpuCatalog.kext
	shasum -a 256 $(BIN) $(OUT)/Info.plist
