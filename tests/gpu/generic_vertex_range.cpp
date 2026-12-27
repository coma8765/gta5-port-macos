#include "gpu/vertex_range.hpp"

#include <array>
#include <stdexcept>

using namespace ps5::gpu;

namespace {
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class Action>
void reject(Action&& action, const char* message) {
    try {
        action();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(message);
}

std::array<Word, 8> descriptors(Word capacity = 32) {
    return {0x34567000, 0x00200012, capacity, 0x0004dfac,
            0x34567010, 0x00200012, capacity, 0x00038fac};
}

void generic_capacity_and_range() {
    const auto words = descriptors();
    const auto range = plan_vertex_range(words, 7, 9, FramePolicy::generic, 0x2c9400);
    require(range.base == 0x1234567000ull && range.capacity == 32 &&
                range.selected_address == range.base + 9 * 32 && range.selected_bytes == 7 * 32,
            "generic vertex range planning");
    const auto large = descriptors(UINT32_MAX);
    const auto tail = plan_vertex_range(large, 3, UINT32_MAX - 3, FramePolicy::generic);
    require(tail.selected_address == tail.base + (Address(UINT32_MAX) - 3) * 32,
            "large vertex offset truncated");
    reject([&] { plan_vertex_range(large, 3, UINT32_MAX - 2, FramePolicy::generic); },
           "wrapped vertex interval accepted");
    reject([&] { plan_vertex_range(large, generic_vertex_budget + 1, 0, FramePolicy::generic); },
           "oversized vertex interval accepted");
    auto bad = words;
    bad[6] = 31;
    reject([&] { plan_vertex_range(bad, 7, 9, FramePolicy::generic); },
           "mismatched descriptor capacity accepted");
    bad = words;
    bad[4] += 32;
    reject([&] { plan_vertex_range(bad, 7, 9, FramePolicy::generic); },
           "non-adjacent vertex descriptor accepted");
    bad = words;
    bad[3] = 0x01014fac;
    reject([&] { plan_vertex_range(bad, 7, 9, FramePolicy::generic); },
           "noncanonical generic vertex control accepted");
    reject([&] { plan_vertex_range(words, 7, 30, FramePolicy::generic); },
           "generic vertex range overflow accepted");
}

void profiled_compatibility() {
    auto words = descriptors(6);
    words[3] = 0x01014fac;
    words[7] = 0x01014fac;
    const auto range = plan_vertex_range(words, 6, 0, FramePolicy::profiled);
    require(range.selected_bytes == 192, "profiled XYUV descriptor compatibility");
    reject([&] { plan_vertex_range(words, 7, 0, FramePolicy::generic); },
           "generic accepted XYUV controls");
}
}

int main() try {
    generic_capacity_and_range();
    profiled_compatibility();
} catch (const Error& error) {
    throw std::runtime_error(error.reason);
}
