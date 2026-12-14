#pragma once
#include <stdint.h>

#define JK_CATALOG "JKVgpuCatalog"
#define JK_PUBLISHED "JKVgpuPublished"
#define JK_PLUGIN_NAME "JKIOGPU"
#define JK_PLUGIN_CLASS "JKIOGPUDevice"
#define JK_METAL_BACKEND "JKMetalBackend"

enum {
    JK_ATTACH_ONLY = 0x4A4B1000,
    JK_PUBLISH_IOKIT = 0x4A4B1001,
    JK_PUBLISH_METAL = 0x4A4B1002,
    JK_PUBLISH_DISPLAY = 0x4A4B1003,
    JK_PUBLISH_METAL_DISPLAY = 0x4A4B1004,
    JK_PUBLISH_PCI_DISPLAY = 0x4A4B1005,
    JK_PUBLISH_PCI_METAL = 0x4A4B1006,
    JK_PUBLISH_PIPE = 0x4A4B1007,
    JK_PUBLISH_SURFACES = 0x4A4B1008,
    JK_STAGE_METAL = 0x4A4B1009,
    JK_REMATCH_METAL = 0x4A4B100A
};

enum {
    JK_CATALOG_SNAPSHOT = 0,
    JK_ACCESS_VERSION = 1,
    JK_ACCESS_PAGE = 128,
    JK_ACCESS_PAGES = 4,
    JK_CATALOG_ACTIVATE = 4,
    JK_ACCESS_LIMIT = JK_ACCESS_PAGE * JK_ACCESS_PAGES,
    JK_ACCESS_CLIENT = 1,
    JK_ACCESS_PROPERTY = 2,
    JK_ACCESS_PIPE = 3,
    JK_ACCESS_BOUND_PIPE = 4,
    JK_ACCESS_TX_FLAGS = 5,
    JK_ACCESS_TX_DIRTY = 6,
    JK_ACCESS_SURFACE = 7,
    JK_ACCESS_SURFACE_MODE = 8,
    JK_ACCESS_SURFACE_SHAPE = 9,
    JK_ACCESS_SCANOUT = 10,
    JK_ACCESS_GAMMA_INPUT = 11,
    JK_ACCESS_GAMMA_DECODE = 12,
    JK_ACCESS_GAMMA_APPLY = 13,
    JK_ACCESS_GAMMA_KEEP = 14,
    JK_ACCESS_GAMMA_ERROR = 15,
    JK_KEY_METAL = 1,
    JK_KEY_DEVICE_CLASS = 2,
    JK_KEY_ACCELERATOR_PROPERTIES = 3,
    JK_KEY_ACCELERATOR_INDEX = 4,
    JK_KEY_ACCELERATOR_TYPES = 5,
    JK_KEY_DISPLAY_PIPE_CAPS = 6
};

typedef struct {
    uint32_t pid, kind, key, result;
    uint32_t first, count;
} JKAccessRecord;

typedef struct {
    uint64_t entry;
    uint32_t version, mode;
    uint32_t events, pending, pipes, dropped;
    uint32_t used, reserved;
    JKAccessRecord rows[JK_ACCESS_LIMIT];
} JKAccessSnapshot;

#define JK_ACCESS_HEADER_BYTES __builtin_offsetof(JKAccessSnapshot, rows)
#define JK_ACCESS_PAGE_BYTES (JK_ACCESS_HEADER_BYTES + JK_ACCESS_PAGE * sizeof(JKAccessRecord))
