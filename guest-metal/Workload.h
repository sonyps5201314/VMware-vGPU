#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

uint64_t drawSession(id<MTLDevice> device, NSBundle *bundle, uint8_t seed, bool present);
