#pragma once

#include "RgfxPipeColor.hpp"

// 系统传来交错的 IEEE 754 单精度值。内核中只做整数运算，转换到 IOFramebuffer 的三段 16 位通道。
class JKPostGamma {
public:
    static constexpr uint32_t samples = 256;
    static constexpr uint32_t maxInput = kRgfxGammaHeaderSize + kRgfxGammaMaxEntries * kRgfxGammaEntrySize;
    enum class Decode { Stage, Ignored, Invalid, Unsupported };

    uint16_t values[3][samples]{};
    uint32_t count = 0;
    bool identity = false;
    bool sourceLinear = false;
    uint32_t different = 0;
    uint32_t maxError = 0;

    static bool unorm16(uint32_t bits, uint16_t &out) {
        if (bits == 0x80000000u)
            bits = 0;
        if (bits > 0x3f800000u)
            return false;
        const uint32_t exponent = bits >> 23;
        const uint32_t shift = 150 - exponent;
        if (shift > 40) {
            out = 0;
            return true;
        }
        const uint64_t v = (bits & 0x7fffffu) | 0x800000u;
        out = static_cast<uint16_t>((v * 65535 + (1ull << (shift - 1))) >> shift);
        return true;
    }

    // 直接用有理数比较原始单精度输入和 i / last，绝对误差上限为 2^-23。
    // 先比较源表再量化，避免把舍入边界两侧的相邻值当成一次 16 位调色。
    static bool linear(uint32_t bits, uint32_t i, uint32_t last) {
        if (!i)
            return (bits & 0x7fffffffu) == 0;
        if (i == last)
            return bits == 0x3f800000u;
        if (bits > 0x3f800000u)
            return false;
        const uint32_t shift = 150 - (bits >> 23);
        if (shift > 41)
            return false;
        const uint64_t value = static_cast<uint64_t>((bits & 0x7fffffu) | 0x800000u) * last;
        const uint64_t ideal = static_cast<uint64_t>(i) << shift;
        const uint64_t delta = value > ideal ? value - ideal : ideal - value;
        return delta <= (static_cast<uint64_t>(last) << (shift - 23));
    }

    Decode decode(const uint8_t *input, uint32_t length, uint32_t transaction, uint32_t selector) {
        RgfxGammaArgs args{};
        if (length > maxInput || !rgfxGammaDecode(input, length, &args) ||
            length != kRgfxGammaHeaderSize + args.count * kRgfxGammaEntrySize)
            return Decode::Invalid;
        const auto action = rgfxGammaAction(selector, args, transaction);
        if (action == RgfxGammaAction::BadArgument)
            return Decode::Invalid;
        if (action == RgfxGammaAction::Ignore)
            return Decode::Ignored;
        if (selector != kRgfxPipePostGamma || args.count == 1)
            return Decode::Unsupported;
        count = args.count;
        identity = true;
        sourceLinear = true;
        different = maxError = 0;
        const uint8_t *entries = input + kRgfxGammaHeaderSize;
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t numerator = static_cast<uint64_t>(i) * 65535 + (count - 1) / 2;
            const uint32_t expected = static_cast<uint32_t>(numerator / (count - 1));
            const uint32_t first = rgfxColorRead32(entries, i * kRgfxGammaEntrySize);
            sourceLinear &= linear(first, i, count - 1);
            for (uint32_t c = 0; c < 3; ++c) {
                uint16_t checked;
                const uint32_t value = rgfxColorRead32(entries, i * kRgfxGammaEntrySize + c * 4);
                if (!unorm16(value, checked))
                    return Decode::Unsupported;
                sourceLinear &= value == first;
                if (checked != expected) {
                    ++different;
                    const uint32_t error = checked > expected ? checked - expected : expected - checked;
                    if (error > maxError)
                        maxError = error;
                }
            }
        }
        // 没有表项表示关闭校正。其他长度的曲线按屏幕的 256 个采样点做线性插值。
        for (uint32_t c = 0; c < 3; ++c) {
            for (uint32_t i = 0; i < samples; ++i) {
                uint32_t encoded = i * 257;
                if (count) {
                    const uint32_t pos = i * (count - 1);
                    const uint32_t lo = pos / (samples - 1);
                    const uint32_t fraction = pos % (samples - 1);
                    const uint32_t hi = lo + (fraction ? 1 : 0);
                    uint16_t a, b;
                    if (!unorm16(rgfxColorRead32(entries, lo * kRgfxGammaEntrySize + c * 4), a) ||
                        !unorm16(rgfxColorRead32(entries, hi * kRgfxGammaEntrySize + c * 4), b))
                        return Decode::Unsupported;
                    encoded = (a * (255 - fraction) + b * fraction + 127) / 255;
                }
                values[c][i] = static_cast<uint16_t>(encoded);
                identity &= encoded == i * 257;
            }
        }
        return Decode::Stage;
    }

    bool unchanged(bool passthrough) const { return passthrough && sourceLinear && identity; }
};
