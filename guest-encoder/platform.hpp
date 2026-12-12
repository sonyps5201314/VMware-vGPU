#pragma once
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstring>

#if defined(_MSC_VER) && !defined(__clang__)
#define __builtin_expect(expression, hint) (expression)
#define VGPU_ATTR_always_inline __forceinline
#define VGPU_ATTR(name) VGPU_ATTR_##name
#define __attribute__(spec) VGPU_ATTR spec
#endif

#ifdef _WIN32
constexpr int CLOCK_UPTIME_RAW = 0;
inline std::uint64_t clock_gettime_nsec_np(int)
{
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
#endif
