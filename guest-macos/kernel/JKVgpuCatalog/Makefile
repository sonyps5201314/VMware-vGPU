SDK := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-path)
VERSION := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-version)
OUT := build/JKVgpuCatalog.kext/Contents
BIN := $(OUT)/MacOS/JKVgpuCatalog
ARCH := -arch x86_64 -mmacosx-version-min=$(VERSION) -isysroot "$(SDK)"
VPATH := ../JKVgpuBridge:../JKVgpuMetal
KFLAGS := $(ARCH) -I../JKVgpuBridge -I../JKVgpuMetal -mkernel -DKERNEL -nostdinc -isystem "$(SDK)/System/Library/Frameworks/Kernel.framework/Headers" \
	-Os -Wall -Wextra -Werror -Wno-deprecated-declarations

.PHONY: all check
all: $(BIN) $(OUT)/Info.plist

build/Catalog.o: Catalog.cpp Catalog.h MetalNode.h Window.h Makefile
	@mkdir -p build
	xcrun clang++ $(KFLAGS) -std=c++17 -fapple-kext -fno-exceptions -fno-rtti -c $< -o $@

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

check: all
	file $(BIN)
	xcrun nm -g $(BIN) | grep -E ' (_kmod_info|__realmain|__antimain)$$'
	kmutil libraries --bundle-path build/JKVgpuCatalog.kext
	shasum -a 256 $(BIN) $(OUT)/Info.plist
