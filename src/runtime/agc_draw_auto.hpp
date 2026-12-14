#pragma once
#include "runtime/agc_queue.hpp"

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1469
inline constexpr auto draw_auto_nid = "Yw0jKSqop+E";
inline bool draw_auto_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", draw_auto_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// DcbDraw/src/DrawIndexed.cpp and Command/src/Draw.cpp (DrawInitiator).
inline uint64_t agc_draw_auto(cpu::Engine& engine, const cpu::Registers& args) {
    if (args.rsi != 6 || args.rdx != 0x40000000)
        throw std::runtime_error("unsupported_agc_auto_draw");
    // This modifier selects automatic indices with no initiator flags.
    return append_agc_packet(engine, args.rdi, std::array{0xc0012d00u, uint32_t(args.rsi), 2u});
}
}
