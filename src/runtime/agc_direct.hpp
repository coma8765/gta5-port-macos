#pragma once
#include "runtime/agc_queue.hpp"

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1437
inline constexpr auto sh_direct_nid = "n2fD4A+pb+g";
inline bool sh_direct_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", sh_direct_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// Cb/src/Registers.cpp:26-29 and Command/src/Packet.cpp:93-99,261-268.
// A null source reserves space for the caller to fill in place. The returned
// pointer addresses the packet header, two words before that payload.
inline uint64_t agc_sh_direct(cpu::Engine& engine, const cpu::Registers& args) {
    if ((args.rsi != 0x8c && args.rsi != 12) || args.rdx || args.rcx != 12)
        throw std::runtime_error("unsupported_agc_sh_direct");
    return append_agc_packet<2, 12>(engine, args.rdi, std::array{0xc00c7600u, uint32_t(args.rsi)});
}
}
