include Makefile

.PHONY: vgpu-metal-core vgpu-metal vgpu-service
vgpu-metal-core: $(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH)

vgpu-service: build/gpu-provider build/JKIOGPU.bundle/Contents/MacOS/JKIOGPU

vgpu-metal: build/metal-queue build/port-app build/gpu-provider build/bundle-check build/Reims.bundle/Contents/MacOS/reims-graphics \
	build/JKWindow.bundle/Contents/MacOS/JKWindow build/JKIOGPU.bundle/Contents/MacOS/JKIOGPU

build/Paint.inc: ../../crates/reims-vgpu-vulkan/metallibs/depth_denormals.metallib
	@mkdir -p $(@D)
	/usr/bin/xxd -i < $< > $@

build/workload.o: Queue.mm Workload.h build/Paint.inc
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) -c Queue.mm -o $@

build/metal-queue: build/workload.o QueueMain.mm Workload.h JKMetalSession.h
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) QueueMain.mm build/workload.o \
		-framework Metal -framework Foundation -framework IOSurface -framework AppKit \
		-framework QuartzCore -o $@

build/port-app: build/workload.o PortApp.mm Workload.h Accelerator.h MetalNode.h Catalog.h Window.h
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) PortApp.mm build/workload.o \
		-framework Metal -framework Foundation -framework IOSurface -framework AppKit \
		-framework QuartzCore -framework IOKit -framework CoreGraphics -o $@

build/gpu-provider: Provider.cpp ProviderLink.hpp Multiplex.hpp Profile.hpp MetalNode.h VMnet.hpp Window.h MappedWindow.h Accelerator.h Catalog.h
	@mkdir -p $(@D)
	$(CXX) -arch $(ARCH) $(filter-out -mmacosx-version-min=%,$(CXXFLAGS)) \
		-mmacosx-version-min=13.0 Provider.cpp -framework IOKit -framework CoreFoundation -o $@

DEVICE_INPUTS = $(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH) Device.mm Catalog.h JKMetalSession.h VMnet.hpp Profile.hpp ProviderLink.hpp \
		WindowTransport.hpp WindowResources.hpp Window.h Accelerator.h MetalNode.h MappedWindow.h build/Paint.inc

build/JKWindow.bundle/Contents/MacOS/JKWindow: $(DEVICE_INPUTS) JKWindow.plist
	@mkdir -p $(@D)
	plutil -lint JKWindow.plist
	cp JKWindow.plist build/JKWindow.bundle/Contents/Info.plist
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) $(PROTOCOL_QUIET) -bundle \
		$(CORE_OBJ_ARCH) $(WRAP_OBJ_ARCH) Device.mm $(FRAMEWORKS) -framework CoreVideo -o $@

build/JKCommands.o: JKCommands.mm
	@mkdir -p $(@D)
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) $(SDK_COMPAT) $(PROTOCOL_FLAGS) -c $< -o $@

build/JKIOGPU.bundle/Contents/MacOS/JKIOGPU: $(DEVICE_INPUTS) JKIOGPU.plist build/JKCommands.o
	@mkdir -p $(@D)
	plutil -lint JKIOGPU.plist
	cp JKIOGPU.plist build/JKIOGPU.bundle/Contents/Info.plist
	$(CXX) -arch $(ARCH) $(CXXFLAGS) $(OBJCXXFLAGS) $(PROTOCOL_QUIET) -bundle \
		-DJK_IOGPU_BASE=1 -DJKWindowDevice=JKIOGPUDevice \
		$(CORE_OBJ_ARCH) $(filter-out %/RgfxCommandObjects.o,$(WRAP_OBJ_ARCH)) build/JKCommands.o Device.mm $(FRAMEWORKS) $(PRIVFW) -framework CoreVideo -o $@

build/bundle-check: BundleCheck.m
	@mkdir -p $(@D)
	xcrun clang -arch $(ARCH) -isysroot $(SDK) -fobjc-arc -Wall -Werror $< \
		-framework Foundation -framework IOKit -framework Metal -o $@

build/Reims.bundle/Contents/MacOS/reims-graphics: $(BUNDLEBIN) Info.plist
	@mkdir -p $(@D)
	cp Info.plist build/Reims.bundle/Contents/
	cp $(BUNDLEBIN) $@
