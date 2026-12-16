#pragma once
#include "runtime/agc_indirect.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// The guest clears five template bits, then ORs the entire state dword.
using UcPair = std::array<uint32_t, 2>;
inline UcPair expected_uc_pair(UcPair pattern, uint32_t state) {
    pattern[1] = (pattern[1] & ~31u) | state;
    return pattern;
}

inline bool valid_uc_pair(cpu::Engine& engine, uint64_t layout, uint64_t value_address,
                          uint64_t source, uint64_t dst, bool copied, bool lines = false) {
    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, 8> pattern{}, data{};
    std::array<uint8_t, 4> state{};
    auto& memory = engine.memory();
    if (!layout || !value_address || !source || !dst || !engine.gpu_readable(dst, data.size()) ||
        memory.read(layout, pattern) != cpu::CopyResult::ok ||
        memory.read(value_address, state) != cpu::CopyResult::ok ||
        memory.read(source, data) != cpu::CopyResult::ok) return false;
    const auto expected = expected_uc_pair(std::bit_cast<UcPair>(pattern), std::bit_cast<uint32_t>(state));
    if (lines && (std::bit_cast<uint32_t>(state) != 2 || expected[1] != 2)) return false;
    if (std::bit_cast<UcPair>(data) != expected) return false;
    return !copied || (memory.read(dst, pattern) == cpu::CopyResult::ok && pattern == data);
}

// The two update callers share a register list and can produce identical
// bytes. Only the caller that populated the next entry may publish it.
class PendingUcPair {
    uint64_t profile{}, source{}, pair{};
public:
    void copied(uint64_t sp, uint64_t address, uint64_t word) {
        if (profile || !sp || !address) throw std::runtime_error("invalid_uc_pair_copy");
        profile = sp;
        source = address;
        pair = word;
    }

    uint64_t add(cpu::Engine& engine, const cpu::Registers& args, uint64_t address, uint64_t word) {
        if (!profile || args.rsp != profile || address != source || word != pair || args.rsi != 1)
            throw std::runtime_error("invalid_uc_pair_add");
        const auto status = agc_uc_add(engine, args);
        *this = {};
        return status;
    }
};
}
