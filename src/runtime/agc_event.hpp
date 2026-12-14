#pragma once
#include "runtime/agc_queue.hpp"

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1485
inline constexpr auto event_write_nid = "aJf+j5yntiU";
inline bool event_write_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", event_write_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// DcbFlow/src/Sync.cpp:31-44 and Command/src/Packet.cpp:40-43,238-246.
// Only the three observed addressless events. Event 16 uses event index 4.
inline uint64_t agc_event_write(cpu::Engine& engine, const cpu::Registers& args) {
    if (args.rdx || (args.rsi != 16 && args.rsi != 46 && args.rsi != 44))
        throw std::runtime_error("unsupported_agc_event_write");
    const auto payload = args.rsi == 16 ? 0x410u : uint32_t(args.rsi);
    return append_agc_packet(engine, args.rdi, std::array{0xc0004600u, payload});
}
}
