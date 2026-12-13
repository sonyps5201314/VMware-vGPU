include Makefile

.PHONY: vgpu-metal-core vgpu-metal
vgpu-metal-core: $(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH)

vgpu-metal: build/metal-queue build/bundle-check build/Reims.bundle/Contents/MacOS/reims-graphics

build/Paint.inc: ../../crates/reims-vgpu-vulkan/metallibs/depth_denormals.metallib
	@mkdir -p $(@D)
	/usr/bin/xxd -i < $< > $@

build/metal-queue: $(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH) Queue.mm WindowTransport.hpp Window.h MappedWindow.h build/Paint.inc
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) $(PROTOCOL_QUIET) \
		$(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH) Queue.mm $(FRAMEWORKS) -framework CoreVideo \
		-framework AppKit -framework QuartzCore -o $@

build/bundle-check: BundleCheck.m
	@mkdir -p $(@D)
	xcrun clang -arch $(ARCH) -isysroot $(SDK) -fobjc-arc -Wall -Werror $< \
		-framework Foundation -framework IOKit -framework Metal -o $@

build/Reims.bundle/Contents/MacOS/reims-graphics: $(BUNDLEBIN) Info.plist
	@mkdir -p $(@D)
	cp Info.plist build/Reims.bundle/Contents/
	cp $(BUNDLEBIN) $@
