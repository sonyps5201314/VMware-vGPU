#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static int work(id<MTLDevice> device) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue)
        return 3;
    const NSUInteger length = 16384;
    id<MTLBuffer> source = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    id<MTLBuffer> target = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!source || !target)
        return 4;
    for (unsigned i = 0; i < 3; ++i) {
        @autoreleasepool {
            uint8_t *bytes = source.contents;
            for (NSUInteger j = 0; j < length; ++j)
                bytes[j] = (uint8_t)(i * 79 + j * 11 + (j >> 8));
            memset(target.contents, 0, length);
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            if (!blit)
                return 5;
            [blit copyFromBuffer:source sourceOffset:0 toBuffer:target destinationOffset:0 size:length];
            [blit endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error ||
                memcmp(target.contents, bytes, length))
                return 6;
        }
    }
    printf("SYSTEM_COPY bytes=%lu commands=3\n", (unsigned long)length * 3);
    return 0;
}

static int observe(BOOL startup) {
    dispatch_semaphore_t added = dispatch_semaphore_create(0);
    __block id<MTLDevice> announced = nil;
    id<NSObject> observer = nil;
    NSArray *initial = MTLCopyAllDevicesWithObserver(&observer, ^(id<MTLDevice> device, MTLDeviceNotificationName name) {
        if ([name isEqualToString:MTLDeviceWasAddedNotification]) {
            announced = device;
            dispatch_semaphore_signal(added);
        }
    });
    if (!observer || initial.count || MTLCreateSystemDefaultDevice())
        return 8;
    printf("SYSTEM_WAIT pid=%d count=0\n",getpid());
    if (getchar() != 'G')
        return 9;
    const long missed = dispatch_semaphore_wait(added, dispatch_time(DISPATCH_TIME_NOW, 5*NSEC_PER_SEC));
    MTLRemoveDeviceObserver(observer);
    id<MTLDevice> live = MTLCreateSystemDefaultDevice();
    NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
    printf("SYSTEM_ADDED pid=%d announced=%llu current=%llu count=%lu\n",getpid(),
           announced.registryID, live.registryID, (unsigned long)devices.count);
    if (missed || !announced || !live || devices.count != 1 ||
        announced.registryID != live.registryID || devices.firstObject.registryID != live.registryID)
        return 10;
    int result = work(announced);
    if (startup && !result) {
        struct timeval tv = {};
        struct stat state = {};
        if (gettimeofday(&tv, NULL) || stat("/dev/console", &state))
            return 11;
        printf("SYSTEM_BOOT_COPY pid=%d time_us=%llu console_uid=%u actor_uid=%u\n",
               getpid(), (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec, state.st_uid, geteuid());
    }
    return result;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const BOOL startup = argc == 2 && !strcmp(argv[1],"--wait-at-boot");
        const BOOL watching = startup || (argc == 2 && !strcmp(argv[1],"--wait-for-device"));
        if (!watching && argc != 1)
            return 1;
        alarm(watching ? 75 : 8);
        setbuf(stdout, NULL);
        printf("SYSTEM_CLIENT pid=%d\n", getpid());
        @try {
            if (watching)
                return observe(startup);
            NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
            printf("SYSTEM_COUNT devices=%lu\n", (unsigned long)devices.count);
            for (id<MTLDevice> device in devices)
                printf("SYSTEM_DEVICE id=%llu name=%s\n", device.registryID, device.name.UTF8String);
            id<MTLDevice> primary = MTLCreateSystemDefaultDevice();
            printf("SYSTEM_DEFAULT id=%llu\n", primary.registryID);
            if (devices.count != 1 || !primary || primary.registryID != devices.firstObject.registryID)
                return 2;
            return work(primary);
        } @catch (NSException *exception) {
            fprintf(stderr, "SYSTEM_EXCEPTION %s %s\n", exception.name.UTF8String,
                    exception.reason.UTF8String);
            return 7;
        }
    }
}
