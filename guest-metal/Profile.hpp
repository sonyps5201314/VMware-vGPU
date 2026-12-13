#pragma once
#include "reims_graphics_wire.h"

namespace jk {
struct Profile {
    uint32_t magic;
    uint32_t version;
    uint64_t features;
    RgfxDeviceInfo info;

    bool valid() const {
        return magic == RGFX_MAGIC && version == RGFX_VERSION && (features & RGFX_FEATURE_CB_SUBMITTED) &&
               info.version == RGFX_DEVICE_INFO_VERSION && info.name_len && info.name_len <= sizeof(info.name) &&
               info.architecture_name_len <= sizeof(info.architecture_name) &&
               info.family_count <= RGFX_DEVICE_INFO_FAMILIES &&
               info.format_count <= RGFX_DEVICE_INFO_FORMATS &&
               info.feature_set_count <= RGFX_DEVICE_INFO_FEATURE_SETS;
    }
};
static_assert(sizeof(Profile) == 16 + sizeof(RgfxDeviceInfo));
}
