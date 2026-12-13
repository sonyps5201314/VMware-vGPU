SDK := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-path)
VERSION := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-version)
OUT := build/JKVgpuBridge.kext/Contents
BIN := $(OUT)/MacOS/JKVgpuBridge
ARCH := -arch x86_64 -mmacosx-version-min=$(VERSION) -isysroot "$(SDK)"
KFLAGS := $(ARCH) -mkernel -DKERNEL -nostdinc -isystem "$(SDK)/System/Library/Frameworks/Kernel.framework/Headers" \
	-Os -Wall -Wextra -Werror -Wno-deprecated-declarations

.PHONY: all check
all: $(BIN) $(OUT)/Info.plist build/window-check

build/Bridge.o: Bridge.cpp Window.h Makefile
	@mkdir -p build
	xcrun clang++ $(KFLAGS) -std=c++17 -fapple-kext -fno-exceptions -fno-rtti -c $< -o $@

build/Module.o: Module.c Makefile
	@mkdir -p build
	xcrun clang $(KFLAGS) -std=c11 -c $< -o $@

$(BIN): build/Bridge.o build/Module.o
	@mkdir -p $(@D)
	xcrun clang++ $(ARCH) -nostdlib -Wl,-kext $^ -lkmodc++ -lkmod -o $@

$(OUT)/Info.plist: Info.plist
	plutil -lint $<
	@mkdir -p $(@D)
	cp $< $@

build/window-check: WindowCheck.cpp WindowGPU.cpp MappedWindow.h Window.h reims_graphics_wire.h Makefile
	@mkdir -p build
	xcrun clang++ $(ARCH) -std=c++17 -Wall -Wextra -Werror WindowCheck.cpp WindowGPU.cpp -framework IOKit -framework CoreFoundation -o $@

check: all
	file $(BIN) build/window-check
	xcrun nm -g $(BIN) | grep -E ' (_kmod_info|__realmain|__antimain)$$'
	kmutil libraries --bundle-path build/JKVgpuBridge.kext
	build/window-check --layout
	shasum -a 256 $(BIN) $(OUT)/Info.plist build/window-check
