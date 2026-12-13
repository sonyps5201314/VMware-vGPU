#include "Pipe.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

int main() {
    using S = JKPipeState::Status;
    unsigned checked = 0;
    for (uint32_t size : {kRgfxPipeTransactionBytesShort, kRgfxPipeTransactionBytes}) {
        JKPipeState pipe;
        JKPipeState::Description meta{};
        uint8_t buffer[kRgfxPipeTransactionBytes]{};
        auto begin = [&] {
            const auto id = pipe.begin();
            std::memcpy(buffer + 0x10, &id, sizeof(id));
            return id;
        };
        auto id = begin();
        assert(pipe.submit(buffer, size-1, meta) == S::Invalid);
        assert(pipe.wait(id) == S::NotReady);
        assert(pipe.submit(buffer, size, meta) == S::Complete && !meta.flags);
        assert(pipe.submit(buffer, size, meta) == S::Invalid && pipe.wait(id) == S::Complete);
        for (unsigned pos = 0; pos < size; ++pos) {
            if (pos >= 0x10 && pos < 0x14)
                continue;
            id = begin();
            buffer[pos] = 1;
            assert(pipe.submit(buffer, size, meta) == S::Unsupported && meta.flags);
            assert(pipe.wait(id) != S::Complete);
            buffer[pos] = 0;
            ++checked;
        }
        begin();
        pipe.refusedColor();
        assert(pipe.submit(buffer, size, meta) == S::Unsupported && meta.flags == JKPipeState::Gamma);
        begin();
        buffer[0x18] = buffer[0x20] = buffer[0x100] = 1;
        buffer[0] = 0x40;
        assert(pipe.submit(buffer, size, meta) == S::Unsupported);
        assert((meta.flags & (JKPipeState::Image | JKPipeState::Matrix | JKPipeState::Notify)) ==
               (JKPipeState::Image | JKPipeState::Matrix | JKPipeState::Notify));
        std::memset(buffer, 0, sizeof(buffer));
        const auto old = begin();
        id = pipe.begin();
        assert(pipe.submit(buffer, size, meta) == S::Invalid && pipe.wait(old) != S::Complete);
        std::memcpy(buffer + 0x10, &id, sizeof(id));
        assert(pipe.submit(buffer, size, meta) == S::Complete && pipe.wait(id) == S::Complete);
    }
    std::printf("JK_PIPE sizes=264,280 declined=%u\n",checked);
}
