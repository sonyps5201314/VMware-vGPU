#pragma once

#include "Window.h"
#include "RgfxIOGPUReplies.hpp"

namespace jk {
struct DeviceReply {
    uint8_t bytes[kRgfxIOGPUDeviceInfoSize] = {};
    uint32_t length = 0;

    bool build(uint32_t selector, uint32_t inputs, uint32_t outputs, uint64_t inputBytes,
               uint64_t outputBytes) {
        length = rgfxIOGPUDeviceReplySize(selector, inputs, outputs, inputBytes, outputBytes);
        if (!length || length > sizeof(bytes))
            return false;
        // 本节点只提供桥接窗口。尚未连上 Windows 设备时不声明独占显存。
        rgfxIOGPUDeviceReply(selector, bytes, 0, JK_WINDOW_SIZE);
        return true;
    }
};
}
