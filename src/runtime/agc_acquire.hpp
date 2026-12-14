#pragma once
#include "runtime/agc_queue.hpp"

namespace ps5::runtime {
// claimore22/ps5rs 6122a08e05bebf74f997358fa6ed3138e11fedeb,
// data/stubs/by_library/libSceAgc.txt:25.
inline constexpr auto acquire_nid = "57labkp+rSQ";
inline bool acquire_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", acquire_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// DcbFlow/src/Memory.cpp:13-19 and Command/src/Memory.cpp:10-19.
// Record the two observed ACQUIRE_MEM forms. The caller supplies the aligned
// NOP label for a range acquire and zero for the subsequent global acquire.
inline uint64_t agc_acquire(cpu::Engine& engine, const cpu::Registers& args, uint64_t label,
                            bool surface = false) {
    std::array<uint8_t, 4> poll{};
    if (!args.rsp || args.rsp > UINT64_MAX - 12 ||
        engine.memory().read(args.rsp + 8, poll) != cpu::CopyResult::ok ||
        std::bit_cast<uint32_t>(poll) != 0x190)
        throw std::runtime_error("invalid_agc_acquire_poll");

    using Packet = std::array<uint32_t, 8>;
    if (label) {
        if (args.rsi != 1 || args.rdx || args.rcx != 0x9000 || args.r8 != label || args.r9 != 32 ||
            label % 8 || label > (1ull << 48) - 32 || !engine.gpu_readable(label, 32))
            throw std::runtime_error("invalid_agc_acquire_range");
        // The packet counts all 256-byte blocks touched by the label range.
        const auto blocks = uint32_t(((label & 255) + 32 + 255) >> 8);
        return append_agc_packet(engine, args.rdi, Packet{0xc0065800, 0x80000000, blocks, 0,
            uint32_t(label >> 8), uint32_t(label >> 40), 0x19, 0x9000});
    }
    // Surface synchronization omits the third event and uses a narrower global cache mask.
    const uint32_t mask = surface ? 0x320 : 0xc3a1;
    if (args.rsi || args.rdx != 0x7fc0 || args.rcx != mask || args.r8 != 0x100 || args.r9 != UINT64_MAX)
        throw std::runtime_error("invalid_agc_acquire_global");
    // Whole range starts at block 1 and spans ((1 << 40) - 1) - 1 blocks.
    return append_agc_packet(engine, args.rdi, Packet{0xc0065800, 0x7fc0, 0xfffffffe, 0xff,
        1, 0, 0x19, mask});
}
}
