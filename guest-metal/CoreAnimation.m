#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <unistd.h>

enum { frames = 5, sourceWidth = 1280, sourceHeight = 768 };
static NSUInteger width = 1920, height = 1080;

static void pump(double seconds) {
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:seconds];
    do {
        NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:limit
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event)
            [NSApp sendEvent:event];
        [NSApp updateWindows];
    } while (limit.timeIntervalSinceNow > 0);
}

static CALayer *block(CGRect rect, CGFloat r, CGFloat g, CGFloat b, CGFloat alpha) {
    CALayer *node = [CALayer layer];
    node.frame = rect;
    CGColorRef color = CGColorCreateSRGB(r,g,b,alpha);
    node.backgroundColor = color;
    CGColorRelease(color);
    return node;
}

static BOOL fillImage(IOSurfaceRef surface, unsigned variant) {
    if (IOSurfaceLock(surface,0,NULL))
        return NO;
    uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
    const size_t stride = IOSurfaceGetBytesPerRow(surface);
    if (!bytes || stride < sourceWidth * 4 || IOSurfaceGetAllocSize(surface) / stride < sourceHeight) {
        IOSurfaceUnlock(surface,0,NULL);
        return NO;
    }
    for (unsigned y=0; y<sourceHeight; ++y) {
        uint32_t *p=(uint32_t *)(bytes + y * stride);
        for (unsigned x=0; x<sourceWidth; ++x) {
            int dx=(int)x-(variant ? 476 : 834), dy=(int)y-480;
            unsigned band=y/24;
            uint32_t bg=0xff000000 | ((227-5*band)<<16) | ((142-3*band)<<8) | (93+3*band);
            if (dx*dx+dy*dy<148*148)
                bg=0xffffdfa2;
            if ((int)y<345-abs((int)x-584)/3 || (int)y<285-abs((int)x-1088)/2)
                bg=0xff675a88;
            if (y<120+x/9 || (int)y<264-(int)x/4)
                bg=0xff233958;
            if (y<96)
                bg=0xff172e47;
            p[x]=bg;
        }
    }
    return IOSurfaceUnlock(surface,0,NULL)==kIOReturnSuccess;
}

static BOOL animate(id<MTLDevice> device, CAMetalLayer *screen, NSWindow *window) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue)
        return NO;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!space)
        return NO;
    NSDictionary *options = @{kCARendererMetalCommandQueue:queue, kCARendererColorSpace:(__bridge id)space};
    CGColorSpaceRelease(space);
    NSDictionary *properties = @{
        (__bridge NSString *)kIOSurfaceWidth:@(sourceWidth),
        (__bridge NSString *)kIOSurfaceHeight:@(sourceHeight),
        (__bridge NSString *)kIOSurfaceBytesPerElement:@4,
        (__bridge NSString *)kIOSurfacePixelFormat:@(0x42475241)
    };
    IOSurfaceRef backing = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (!backing)
        return NO;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *root = block(CGRectMake(0,0,width,height),18/255.,34/255.,58/255.,1);
    CALayer *moving = block(CGRectMake(0,0,768,560),244/255.,102/255.,70/255.,0.5);
    CALayer *over = block(CGRectMake(668,316,816,624),42/255.,220/255.,194/255.,0.5);
    CALayer *photo = [CALayer layer];
    photo.frame = CGRectMake(320,156,sourceWidth,sourceHeight);
    photo.contents = (__bridge id)backing;
    photo.opaque = YES;
    printf("CA_IMAGE id=%u\n",IOSurfaceGetID(backing));
    CFRelease(backing);
    [root addSublayer:photo];
    [root addSublayer:moving];
    [root addSublayer:over];
    [CATransaction commit];
    CARenderer *renderer = nil;
    for (unsigned i = 0; i < frames; ++i) {
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [screen nextDrawable];
            if (!drawable || drawable.texture.device != device)
                return NO;
            // CARenderer 可能保留未更新的目标内容。只在交给它之前清为哨兵色。
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = drawable.texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(1,1,0,1);
            id<MTLCommandBuffer> init = [queue commandBuffer];
            [[init renderCommandEncoderWithDescriptor:pass] endEncoding];
            [init commit];
            [init waitUntilCompleted];
            if (init.status != MTLCommandBufferStatusCompleted)
                return NO;
            if (!renderer) {
                renderer = [CARenderer rendererWithMTLTexture:drawable.texture options:options];
                if (!renderer)
                    return NO;
                renderer.layer = root;
                renderer.bounds = root.bounds;
            } else {
                [renderer setDestination:drawable.texture];
            }
            if (i == 0 || i == 3) {
                if (!fillImage((__bridge IOSurfaceRef)photo.contents,i == 3))
                    return NO;
            }
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            moving.frame = CGRectMake(80 + 248*i, 96 + 40*i, 768, 560);
            [CATransaction commit];
            [CATransaction flush];
            // 首次建库时 QuartzCore 可以异步生成管线。预热在同一目标进行，不呈现也不计入屏幕样本。
            if (i == 0) {
                [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
                [renderer addUpdateRect:root.bounds];
                [renderer render];
                [renderer endFrame];
                pump(.5);
                puts("CA_WARM");
            }
            [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
            [renderer addUpdateRect:root.bounds];
            [renderer render];
            [renderer endFrame];
            id<MTLCommandBuffer> end = [queue commandBuffer];
            [end presentDrawable:drawable];
            [end commit];
            [end waitUntilCompleted];
            if (end.status != MTLCommandBufferStatusCompleted || end.error)
                return NO;
            [CATransaction flush];
            pump(0.34);
            NSRect rect = window.frame;
            printf("CA_FRAME index=%u x=%.0f y=%.0f width=%.0f height=%.0f\n",i,
                NSMinX(rect)-NSMinX(window.screen.frame), NSMaxY(window.screen.frame)-NSMaxY(rect),
                NSWidth(rect), NSHeight(rect));
            if (getchar() != 'G')
                return NO;
        }
    }
    renderer.layer = nil;
    return YES;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        alarm(50);
        setbuf(stdout,NULL);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        BOOL full = argc == 2 && strcmp(argv[1],"--display-output") == 0;
        BOOL primary = full || (argc == 2 && strcmp(argv[1],"--primary") == 0);
        CGDirectDisplayID display = CGMainDisplayID();
        id<MTLDevice> device = primary ? CGDirectDisplayCopyCurrentMetalDevice(display) : MTLCreateSystemDefaultDevice();
        printf("CA_DEVICE pid=%d entry=%llu display=%u primary=%d\n",getpid(),device.registryID,display,primary);
        NSScreen *main = NSScreen.mainScreen;
        if (!device || !main || main.backingScaleFactor != 1)
            return 2;
        NSRect area = full ? main.frame : main.visibleFrame;
        if (NSWidth(area) < width || NSHeight(area) < height)
            return 2;
        if (full) {
            width = CGDisplayPixelsWide(display);
            height = CGDisplayPixelsHigh(display);
            if (NSWidth(area) != width || NSHeight(area) != height || width > 4096 || height > 4096 ||
                ((4*width+255) & ~(NSUInteger)255)*height > 16*1024*1024)
                return 2;
        }
        NSRect rect = NSMakeRect(floor(NSMidX(area)-width/2.0),floor(NSMidY(area)-height/2.0),width,height);
        NSWindow *window = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        window.opaque = YES;
        window.hasShadow = NO;
        window.level = full ? NSPopUpMenuWindowLevel : NSFloatingWindowLevel;
        window.contentView.wantsLayer = YES;
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.maximumDrawableCount = 2;
        layer.drawableSize = CGSizeMake(width,height);
        layer.frame = window.contentView.bounds;
        [window.contentView.layer addSublayer:layer];
        [window orderFrontRegardless];
        [CATransaction flush];
        pump(0.25);
        BOOL ok = NO;
        @try {
            ok = animate(device, layer, window);
        } @catch(NSException *e) {
            fprintf(stderr, "CA_ERROR %s\n", e.reason.UTF8String);
        } @finally {
            [window orderOut:nil];
            [layer removeFromSuperlayer];
            layer.device = nil;
            [CATransaction flush];
            pump(0.18);
        }
        printf("CA_FINISHED success=%d\n",ok);
        return ok ? 0 : 3;
    }
}
