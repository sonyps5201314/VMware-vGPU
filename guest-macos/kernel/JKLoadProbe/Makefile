SDK := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-path)
HEADERS := $(SDK)/System/Library/Frameworks/Kernel.framework/Headers
OUT := build/JKLoadProbe.kext/Contents
BIN := $(OUT)/MacOS/JKLoadProbe
SDK_VERSION := $(shell /usr/bin/xcrun --sdk macosx --show-sdk-version)
ARCH := -arch x86_64 -mmacosx-version-min=$(SDK_VERSION) -isysroot "$(SDK)"

.PHONY: all check
all: $(BIN) $(OUT)/Info.plist

build/JKLoadProbe.o: JKLoadProbe.c Makefile
	@mkdir -p build
	xcrun clang $(ARCH) -mkernel -DKERNEL -nostdinc -isystem "$(HEADERS)" \
		-std=c11 -fno-builtin -Os -Wall -Wextra -Werror -c $< -o $@

$(BIN): build/JKLoadProbe.o
	@mkdir -p $(@D)
	xcrun clang $(ARCH) -nostdlib -Wl,-kext $< -lkmod -o $@

$(OUT)/Info.plist: Info.plist
	plutil -lint $<
	@mkdir -p $(@D)
	cp $< $@

check: all
	file $(BIN)
	test "$$(xcrun nm -u $(BIN))" = "_printf"
	xcrun nm $(BIN) | grep -E ' (_kmod_info|__start|__stop|__realmain|__antimain)$$'
	kmutil libraries --bundle-path build/JKLoadProbe.kext
	shasum -a 256 $(BIN) $(OUT)/Info.plist
