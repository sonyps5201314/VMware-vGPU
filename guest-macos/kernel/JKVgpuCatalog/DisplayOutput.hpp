#pragma once

#include "Catalog.h"
#include "PostGamma.hpp"

// 仅传递绑定显示任务已提交的颜色状态与扫描输出尺寸。没有任务地址、图像数据或写入接口。
struct JKDisplayOutput {
    JKOutputHeader header;
    uint32_t table[JK_OUTPUT_LIMIT][4];

    void reset() {
        const auto generation = header.generation;
        header = {};
        header.generation = generation;
    }

    bool flushed(uint32_t pid, uint32_t width, uint32_t height, uint32_t stride) {
        if (!pid || !width || !height || width > 16384 || height > 16384 ||
            stride < 4 * width || (stride & 3) || (header.owner && header.owner != pid))
            return false;
        header.owner = pid;
        header.width = width;
        header.height = height;
        header.stride = stride;
        if (header.flushes != UINT32_MAX)
            ++header.flushes;
        return true;
    }

    bool commit(uint64_t entry, uint32_t pid, uint32_t tx, const void *raw, uint32_t bytes) {
        if (!entry || !pid || !tx || (header.owner && header.owner != pid))
            return false;
        header.entries = 0;
        if (!raw || bytes < 32 || bytes > sizeof(table) || bytes % 16 || header.generation == UINT32_MAX)
            return false;
        const auto count = bytes / 16;
        const auto *src = static_cast<const uint8_t *>(raw);
        uint32_t hash = 2166136261u;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t v = rgfxColorRead32(src, i * 16);
            if (!JKPostGamma::linear(v, i, count - 1) ||
                rgfxColorRead32(src, i * 16 + 4) != v || rgfxColorRead32(src, i * 16 + 8) != v)
                return false;
            table[i][0] = table[i][1] = table[i][2] = v;
            table[i][3] = 0;
            hash = (hash ^ v) * 16777619u;
        }
        header.entry = entry;
        header.version = JK_OUTPUT_VERSION;
        header.owner = pid;
        header.transaction = tx;
        header.entries = count;
        header.checksum = hash;
        ++header.generation;
        return true;
    }

    uint32_t size() const {
        return header.entries && header.flushes ? sizeof(header) + header.entries * 16 : 0;
    }
};
static_assert(sizeof(JKOutputHeader) == 48);
static_assert(__builtin_offsetof(JKDisplayOutput, table) == sizeof(JKOutputHeader));
