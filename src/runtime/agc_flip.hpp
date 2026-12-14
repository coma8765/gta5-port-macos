#pragma once
#include "runtime/agc_queue.hpp"

namespace ps5::runtime {
inline constexpr auto set_flip_nid = "YUeqkyT7mEQ";
inline bool set_flip_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", set_flip_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, DcbState/src/Display.cpp.
// Record a request only. The display still requires an executed submission.
inline uint64_t agc_set_flip(cpu::Engine& engine, const cpu::Registers& args) {
    return append_agc_packet(engine, args.rdi, std::array{0xc004105cu, uint32_t(args.rsi),
        uint32_t(args.rdx), uint32_t(args.rcx), uint32_t(args.r8), uint32_t(args.r8 >> 32)});
}
}
