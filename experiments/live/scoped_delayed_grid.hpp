#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ps5::runtime::live_profile::scoped_detail {
// Called at a packet boundary, never by searching payload words. This
// identifies a candidate only. The planner validates the entire scratch
// sequence and the compute reducer checks its program and ABI separately.
inline size_t delayed_grid(std::span<const uint32_t> words) {
    if (words.size() < 7 || words[0] != 0xc0036300 || words[6] != 0x240 ||
        (words[5] != 0xc00e7600 && words[5] != 0xc0107600)) return 0;
    const size_t barrier = 5 + 2 + ((words[5] >> 16) & 0x3fff);
    const size_t grid = barrier + 55;
    if (words.size() <= grid || words[grid] != 0xc0031500) return 0;
    const auto p = words.subspan(barrier);
    return p[0] == 0xc0004600 && p[2] == 0xc0004600 && p[4] == 0xc0004600 &&
           p[6] == 0xc0004600 && p[8] == 0xc0081000 ? grid : 0;
}

// A direct launch may precede the next program's independent binding
// and full barrier. Both launches still require fresh register evidence.
inline size_t leading_grid(std::span<const uint32_t> words) {
    constexpr size_t launch = 5 + 18;
    if (words.size() < launch + 5 || words[0] != 0xc0036300 ||
        words[5] != 0xc0107600 || words[6] != 0x240 || words[launch] != 0xc0031500)
        return 0;
    return delayed_grid(words.subspan(launch + 5)) ? launch : 0;
}
}
