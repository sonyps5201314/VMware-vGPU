#import "JKMetalSession.h"
#import "Workload.h"
#include <cstdio>
#include <cstring>
#include <unistd.h>

static void require(bool ok, const char *reason) {
    if (!ok) {
        std::fprintf(stderr, "Metal 客户端失败 %s\n", reason);
        _exit(2);
    }
}

int main(int argc, char **argv) {
    alarm(90);
    const bool direct = argc == 4 && (!std::strcmp(argv[1], "--direct-iokit") ||
                                      !std::strcmp(argv[1], "--direct-accelerator"));
    require(direct || argc == 2, "命令行参数");
    @autoreleasepool {
        NSBundle *app = NSBundle.mainBundle;
        NSString *dir = direct ? app.builtInPlugInsPath :
            NSProcessInfo.processInfo.arguments.firstObject.stringByDeletingLastPathComponent;
        NSBundle *bundle = [NSBundle bundleWithPath:[dir stringByAppendingPathComponent:@"JKWindow.bundle"]];
        NSError *error = nil;
        require(bundle && [bundle loadAndReturnError:&error], "加载 JKWindow 设备插件");
        Class<JKMetalSession> plugin = bundle.principalClass;
        require(plugin && [NSBundle bundleForClass:plugin] == bundle &&
                    [bundle.principalClass conformsToProtocol:@protocol(JKMetalSession)], "设备插件入口错误");
        if (direct) {
            require([app.bundleIdentifier isEqualToString:@"local.jk.WindowTest"], "请从开发应用启动");
            require(freopen("/dev/null", "r", stdin) && freopen("/dev/null", "w", stdout),
                    "断开标准输入输出");
            std::fprintf(stderr, "METAL_APP pid=%d detached=1\n", getpid());
            const bool accelerator = !std::strcmp(argv[1], "--direct-accelerator");
            id<JKRemoteDevice> device = [plugin newDeviceAtAddress:argv[2] host:argv[3] accelerator:accelerator];
            require(device && device.sessionSeed, "VMnet 设备初始化失败");
            uint64_t expected;
            @autoreleasepool {
                expected = drawSession(device, bundle, device.sessionSeed, true);
            }
            require([device endSession] == expected && [device endSession] == 0, "远程会话收尾异常");
            std::fprintf(stderr, "RGFXPASS\n");
            return 0;
        }
        return [plugin runMode:argv[1] work:^uint64_t(id<MTLDevice> device, uint8_t seed, bool present) {
          return drawSession(device, bundle, seed, present);
        }];
    }
}
