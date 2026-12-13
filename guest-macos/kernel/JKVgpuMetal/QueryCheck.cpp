#include "MetalNode.h"
#include "Query.hpp"
#include <array>
#include <cstdio>
#include <cstring>

int main() {
    static_assert(JK_METAL_DEVICE_TYPE == 5);
    static_assert(sizeof(jk::DeviceReply::bytes) == 536);
    unsigned accepted = 0, declined = 0;
    for (uint32_t selector : {0u, 1u, 2u, 3u}) {
        for (uint32_t length : {0u, 63u, 64u, 65u, 535u, 536u, 537u}) {
            for (unsigned mask = 0; mask < 8; ++mask) {
                jk::DeviceReply reply;
                std::memset(reply.bytes, 0x5a, sizeof(reply.bytes));
                const bool ok = reply.build(selector, mask & 1, (mask >> 1) & 1,
                                            (mask >> 2) & 1, length);
                const bool expected = mask == 0 && ((selector == 0 && length == 64) ||
                                                    (selector == 2 && length == 536));
                if (ok != expected || reply.length != (expected ? length : 0u))
                    return 1;
                std::array<uint8_t, 536> reference;
                reference.fill(0x5a);
                if (expected) {
                    ++accepted;
                    std::memset(reference.data(), 0, length);
                    if (selector == 0) {
                        const uint64_t window = JK_WINDOW_SIZE;
                        std::memcpy(reference.data() + 32, &window, sizeof(window));
                    }
                } else {
                    ++declined;
                }
                if (std::memcmp(reference.data(), reply.bytes, reference.size()))
                    return 2;
            }
        }
    }
    std::printf("JK_QUERY type=%u accepted=%u declined=%u info=536 config=64 shared=%d\n",
                JK_METAL_DEVICE_TYPE, accepted, declined, JK_WINDOW_SIZE);
    return accepted == 2 && declined == 222 ? 0 : 3;
}
