#pragma once

#define JK_CATALOG "JKVgpuCatalog"
#define JK_PUBLISHED "JKVgpuPublished"
#define JK_PLUGIN_NAME "JKIOGPU"
#define JK_PLUGIN_CLASS "JKIOGPUDevice"

enum {
    JK_ATTACH_ONLY = 0x4A4B1000,
    JK_PUBLISH_IOKIT = 0x4A4B1001,
    JK_PUBLISH_METAL = 0x4A4B1002
};
