include Makefile

.PHONY: vgpu-metal-core vgpu-metal
vgpu-metal-core: $(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH)

vgpu-metal: build/metal-queue build/port-app build/bundle-check build/Reims.bundle/Contents/MacOS/reims-graphics \
	build/JKWindow.bundle/Contents/MacOS/JKWindow

build/Paint.inc: ../../crates/reims-vgpu-vulkan/metallibs/depth_denormals.metallib
	@mkdir -p $(@D)
	/usr/bin/xxd -i < $< > $@

build/workload.o: Queue.mm Workload.h build/Paint.inc
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) -c Queue.mm -o $@

build/metal-queue: build/workload.o QueueMain.mm Workload.h JKMetalSession.h
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) QueueMain.mm build/workload.o \
		-framework Metal -framework Foundation -framework IOSurface -framework AppKit \
		-framework QuartzCore -o $@

build/port-app: build/workload.o PortApp.mm Workload.h Accelerator.h Window.h
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) PortApp.mm build/workload.o \
		-framework Metal -framework Foundation -framework IOSurface -framework AppKit \
		-framework QuartzCore -framework IOKit -o $@

build/JKWindow.bundle/Contents/MacOS/JKWindow: $(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH) Device.mm \
		JKMetalSession.h JKWindow.plist VMnet.hpp WindowTransport.hpp WindowResources.hpp Window.h Accelerator.h MappedWindow.h build/Paint.inc
	@mkdir -p $(@D)
	plutil -lint JKWindow.plist
	cp JKWindow.plist build/JKWindow.bundle/Contents/Info.plist
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) $(PROTOCOL_QUIET) -bundle \
		$(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH) Device.mm $(FRAMEWORKS) -framework CoreVideo -o $@

build/bundle-check: BundleCheck.m
	@mkdir -p $(@D)
	xcrun clang -arch $(ARCH) -isysroot $(SDK) -fobjc-arc -Wall -Werror $< \
		-framework Foundation -framework IOKit -framework Metal -o $@

build/Reims.bundle/Contents/MacOS/reims-graphics: $(BUNDLEBIN) Info.plist
	@mkdir -p $(@D)
	cp Info.plist build/Reims.bundle/Contents/
	cp $(BUNDLEBIN) $@
