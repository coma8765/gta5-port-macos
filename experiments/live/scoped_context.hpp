#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ps5::runtime::live_profile {
// A canonical zero-pair CX restore at the head of the command buffer
// neither dereferences a table nor changes any register. Keep offsets absolute.
inline size_t empty_context_prefix(std::span<const uint32_t> words) {
    return words.size() >= 5 && words[0] == 0xc0039f00 && !words[1] && !words[2] &&
           words[3] == 0x80000000 && !words[4] ? 5 : 0;
}
}
