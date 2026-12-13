#pragma once
#include <stdint.h>

#define JK_SERVICE "JKVgpuBridge"
#define JK_ABI_KEY "JKWindowABI"
#define JK_SIZE_KEY "JKWindowSize"

enum {
    JK_ABI = 1,
    JK_CONNECTION = 0,
    JK_WINDOW = 0,
    JK_SUBMIT = 0,
    JK_COMPLETE = 0x10000,
    JK_UPLOAD = 0x20000,
    JK_DOWNLOAD = 0x40000,
    JK_WINDOW_SIZE = 0x60000
};
