#pragma once
#import <Metal/Metal.h>

// 仅会话入口使用本协议，回调内的资源、队列和编码器均由 Metal 接口创建。
typedef uint64_t (^JKMetalWork)(id<MTLDevice> device, uint8_t seed, bool present);

@protocol JKMetalSession
+ (int)runMode:(const char *)mode work:(JKMetalWork)work;
@end
