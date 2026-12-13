SDK := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-path)
VERSION := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-version)
OUT := build/JKVgpuMetal.kext/Contents
BIN := $(OUT)/MacOS/JKVgpuMetal
ARCH := -arch x86_64 -mmacosx-version-min=$(VERSION) -isysroot "$(SDK)"
UPSTREAM := ../../../reims-vgpu/guest/kext/src
VPATH := ../JKVgpuBridge:../JKVgpuAccelerator:$(UPSTREAM)
KFLAGS := $(ARCH) -I../JKVgpuBridge -I../JKVgpuAccelerator -I$(UPSTREAM) -mkernel -DKERNEL -nostdinc -isystem "$(SDK)/System/Library/Frameworks/Kernel.framework/Headers" \
	-Os -Wall -Wextra -Werror -Wno-deprecated-declarations

.PHONY: all check
all: $(BIN) $(OUT)/Info.plist

build/Metal.o: Metal.cpp Query.hpp MetalNode.h RgfxIOGPUReplies.hpp Accelerator.h Window.h Makefile
	@mkdir -p build
	xcrun clang++ $(KFLAGS) -std=c++17 -fapple-kext -fno-exceptions -fno-rtti -c $< -o $@

build/Module.o: Module.c Makefile
	@mkdir -p build
	xcrun clang $(KFLAGS) -std=c11 -c $< -o $@

$(BIN): build/Metal.o build/Module.o
	@mkdir -p $(@D)
	xcrun clang++ $(ARCH) -nostdlib -Wl,-kext $^ -lkmodc++ -lkmod -o $@

$(OUT)/Info.plist: Info.plist
	plutil -lint $<
	@mkdir -p $(@D)
	cp $< $@

build/query-check: QueryCheck.cpp Query.hpp MetalNode.h RgfxIOGPUReplies.hpp Window.h
	@mkdir -p build
	xcrun clang++ $(ARCH) -I../JKVgpuBridge -I$(UPSTREAM) -std=c++17 -Wall -Wextra -Werror $< -o $@

check: all build/query-check
	build/query-check
	file $(BIN)
	xcrun nm -g $(BIN) | grep -E ' (_kmod_info|__realmain|__antimain)$$'
	kmutil libraries --bundle-path build/JKVgpuMetal.kext
	shasum -a 256 $(BIN) $(OUT)/Info.plist
