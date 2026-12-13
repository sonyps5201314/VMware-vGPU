#include "MappedWindow.h"
#include "reims_graphics_wire.h"
#include <array>
#include <cstdio>
#include <cstring>

static_assert(JK_SUBMIT + RGFX_RING_HEADER_SIZE + 32768 <= JK_COMPLETE);
static_assert(JK_COMPLETE + RGFX_RING_HEADER_SIZE + 16384 <= JK_UPLOAD);
static_assert(JK_UPLOAD + 65536 <= JK_DOWNLOAD);
static_assert(JK_DOWNLOAD + 65536 <= JK_WINDOW_SIZE);

bool exerciseGPU(uint8_t *window, const char *mode);

namespace {
bool layout(uint8_t *p) {
    for (size_t i = 0; i < JK_WINDOW_SIZE; ++i)
        if (p[i])
            return false;
    RgfxCommandBuffer cmd{};
    cmd.header.type = RGFX_CMD_COMMAND_BUFFER;
    cmd.header.size = sizeof(cmd);
    cmd.header.seqno = 1;
    cmd.queue_obj_id = (2ULL << RGFX_CONTEXT_OBJ_ID_SHIFT) + 1;
    cmd.cb_obj_id = cmd.queue_obj_id + 1;
    const auto offset = JK_SUBMIT + RGFX_RING_HEADER_SIZE;
    std::memcpy(p + offset, &cmd, sizeof(cmd));
    std::memset(p + JK_UPLOAD, 0x41, 65536);
    std::memset(p + JK_DOWNLOAD, 0xb2, 65536);
    RgfxCbComplete done{};
    done.header.type = RGFX_EVT_CB_COMPLETE;
    done.header.size = sizeof(done);
    done.header.seqno = cmd.header.seqno;
    done.cb_obj_id = cmd.cb_obj_id;
    std::memcpy(p + JK_COMPLETE + RGFX_RING_HEADER_SIZE, &done, sizeof(done));
    if (std::memcmp(p + offset, &cmd, sizeof(cmd)) ||
        std::memcmp(p + JK_COMPLETE + RGFX_RING_HEADER_SIZE, &done, sizeof(done)))
        return false;
    for (size_t i = 0; i < 65536; ++i)
        if (p[JK_UPLOAD + i] != 0x41 || p[JK_DOWNLOAD + i] != 0xb2)
            return false;
    return true;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--ram-control")) {
        std::array<uint8_t, JK_WINDOW_SIZE> image{};
        return layout(image.data()) && exerciseGPU(image.data(), "ram") ? 0 : 5;
    }
    if (argc == 2 && !std::strcmp(argv[1], "--layout")) {
        std::array<uint8_t, JK_WINDOW_SIZE> image{};
        if (!layout(image.data()))
            return 1;
        std::printf("layout ABI=%d bytes=%d\n", JK_ABI, JK_WINDOW_SIZE);
        return 0;
    }
    const bool gpu = argc == 2 && !std::strcmp(argv[1], "--gpu");
    if (argc != 1 && !gpu)
        return 2;
    return jk::mappedWindow([&](uint8_t *p) { return layout(p) && (!gpu || exerciseGPU(p, "iokit")); });
}
