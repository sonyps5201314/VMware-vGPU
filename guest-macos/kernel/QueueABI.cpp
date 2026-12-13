#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOFramebuffer.h>

#include "RgfxControlRing.hpp"
#include "RgfxQueuePublish.hpp"

#define RGFX_WIRE_SIZE(record, bytes) static_assert(sizeof(record) == (bytes), #record);
#define RGFX_WIRE_REGISTER(reg, offset) static_assert((reg) == (offset), #reg);
#include "reims_graphics_wire_sizes.h"
#undef RGFX_WIRE_REGISTER
#undef RGFX_WIRE_SIZE

static_assert(RGFX_WIRE_SIZES_VERSION == RGFX_VERSION);
static_assert(sizeof(void *) == 8);
static_assert(__is_base_of(IOService, IOFramebuffer));
static_assert(__is_base_of(IOService, IOUserClient));
static_assert(__is_base_of(IOMemoryDescriptor, IOBufferMemoryDescriptor));
static_assert(sizeof(RgfxRingHeader) == RGFX_RING_HEADER_SIZE);
static_assert(__builtin_offsetof(RgfxRingHeader, producer) == 0);
static_assert(__builtin_offsetof(RgfxRingHeader, completed_seqno) == 8);
static_assert(__builtin_offsetof(RgfxRingHeader, consumer) == 64);
static_assert(__builtin_offsetof(RgfxRingHeader, consumer_idle) == 128);
static_assert(__builtin_offsetof(RgfxRingHeader, armed) == 192);
static_assert(sizeof(RgfxCommandBuffer) == 40);
static_assert(sizeof(RgfxCbSubmitted) == 24);
static_assert(sizeof(RgfxCbComplete) == 48);
