#pragma once

#include "ps5/cpu.hpp"
#include "ps5/loader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// The image digest pins the DT_INIT loops. Check their relocated inputs
// before entry, without running any constructor on the host.
inline std::vector<uint64_t> verify_init_tables(const loader::Mapping& main,
                                                cpu::GuestMemory& memory) {
    constexpr uint64_t last = 0x2253790, sentinel = 0x2253310;
    static_assert((last - sentinel) / 8 == 144);
    static_assert(std::endian::native == std::endian::little);
    if (main.module.init != 0x10 || main.module.entry != 0x70 ||
        main.bias % 8 || main.bias > UINT64_MAX - last - 7)
        throw std::runtime_error("invalid_init_layout");

    auto read = [&](uint64_t offset) {
        std::array<uint8_t, 8> bytes{};
        if (memory.read(main.bias + offset, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("init_table_read_denied");
        return std::bit_cast<uint64_t>(bytes);
    };
    // The ascending loop starts at entry and must have no iterations.
    if (read(0x2252640) != main.bias + main.module.entry)
        throw std::runtime_error("unexpected_init_range");

    std::vector<uint64_t> calls;
    for (auto slot = last; slot > sentinel; slot -= 8) {
        auto pc = read(slot);
        if (!pc || pc < main.bias || pc == UINT64_MAX ||
            !std::ranges::any_of(main.module.segments, [&](const loader::Segment& s) {
                const auto offset = pc - main.bias;
                return (s.flags & 3) == 1 && offset >= s.vaddr &&
                       offset - s.vaddr < s.filesz && offset - s.vaddr < s.memsz;
            }))
            throw std::runtime_error("invalid_init_target");
        calls.push_back(pc);
    }
    if (read(sentinel) != UINT64_MAX)
        throw std::runtime_error("invalid_init_sentinel");
    return calls;
}
}
