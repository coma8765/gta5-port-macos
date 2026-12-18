#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <optional>

namespace ps5::runtime {
template<size_t N>
inline std::optional<uint64_t> agc_relative_target(uint64_t pc, const std::array<uint8_t, N>& code) {
    static_assert(N >= 4 && std::endian::native == std::endian::little);
    if (pc > UINT64_MAX - N) return {};
    int32_t displacement{};
    std::memcpy(&displacement, code.data() + N - 4, sizeof(displacement));
    const auto next = pc + N;
    if (displacement < 0) {
        const auto distance = uint64_t(-int64_t(displacement));
        if (distance > next) return {};
        return next - distance;
    }
    if (uint64_t(displacement) > UINT64_MAX - next) return {};
    return next + uint64_t(displacement);
}

struct PrimitiveTailTargets {
    uint64_t interpolant, primitive;
};

// The wrapper calls the interpolant helper, restores its caller's stack,
// then tail-jumps to primitive setup.
inline std::optional<PrimitiveTailTargets> decode_prim_tail(cpu::Engine& engine, uint64_t wrapper) try {
    if (!wrapper || wrapper > UINT64_MAX - 0x78) return {};
    auto branch = [&](uint64_t pc, uint8_t opcode) -> std::optional<uint64_t> {
        std::array<uint8_t, 5> code{};
        engine.read(pc, code);
        if (code[0] != opcode) return {};
        return agc_relative_target(pc, code);
    };
    const auto interpolant = branch(wrapper + 0x4a, 0xe8);
    const auto primitive = branch(wrapper + 0x73, 0xe9);
    if (!interpolant || !primitive) return {};
    return PrimitiveTailTargets{*interpolant, *primitive};
} catch (const std::runtime_error&) {
    return {};
}

inline bool valid_prim_tail(cpu::Engine& engine, uint64_t wrapper,
                            uint64_t interpolant, uint64_t primitive) {
    const auto targets = decode_prim_tail(engine, wrapper);
    return targets && interpolant && primitive &&
           targets->interpolant == interpolant && targets->primitive == primitive;
}

inline bool agc_text_range(uint64_t pc, uint64_t size, uint64_t begin, uint64_t end) {
    return pc >= begin && pc <= end && size <= end - pc;
}

inline bool conditional_prim_slot(cpu::Engine& engine, uint64_t helper, uint64_t slot,
                                  uint64_t begin, uint64_t end) try {
    if (!agc_text_range(helper, 36, begin, end)) return false;
    std::array<uint8_t, 6> jump{};
    engine.read(helper + 30, jump);
    const auto plt = agc_relative_target(helper + 30, jump);
    if (jump[0] != 0x0f || jump[1] != 0x84 || !plt || !agc_text_range(*plt, 6, begin, end))
        return false;
    engine.read(*plt, jump);
    return jump[0] == 0xff && jump[1] == 0x25 && agc_relative_target(*plt, jump) == slot;
} catch (const std::runtime_error&) {
    return false;
}

inline std::optional<uint64_t> dynamic_prim_tail_helper(cpu::Engine& engine, uint64_t wrapper,
                                                        uint64_t slot, uint64_t begin, uint64_t end) {
    if (!agc_text_range(wrapper, 0x78, begin, end)) return {};
    const auto targets = decode_prim_tail(engine, wrapper);
    if (!targets || targets->primitive < 0x70 || targets->primitive == wrapper ||
        targets->interpolant != targets->primitive - 0x70 ||
        !agc_text_range(targets->interpolant, 1, begin, end) ||
        !conditional_prim_slot(engine, targets->primitive, slot, begin, end))
        return {};
    return targets->primitive;
}
}
