#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace ps5::gpu {
// AnyPS5 Pm4.cpp accepts zero indirect register pairs. The canonical
// null CX prefix neither dereferences an address nor changes registers.
inline std::size_t empty_context_prefix(std::span<const uint32_t> words) {
    return words.size() >= 5 && words[0] == 0xc0039f00 && !words[1] && !words[2] &&
           words[3] == 0x80000000 && !words[4] ? 5 : 0;
}
}
