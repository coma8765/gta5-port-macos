#pragma once
#include "runtime/agc_event.hpp"

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8, libSceAgc/DcbFlow/src/Sync.cpp, sceAgcDcbEventWrite.
// Encode only. Addressed events do not access their destination at record time.
inline uint64_t scoped_event_write(cpu::Engine& engine, const cpu::Registers& args) {
    const uint32_t kind = static_cast<uint8_t>(args.rsi);
    if (kind > 0x3f) throw std::runtime_error("invalid_agc_event_type");
    if (kind == 0x38 || kind == 0x39) {
        if (!args.rdx || (args.rdx & 7)) throw std::runtime_error("invalid_agc_event_address");
        return append_agc_packet(engine, args.rdi, std::array<uint32_t, 4>{
            0xc0024600, 0x100u | kind, uint32_t(args.rdx), uint32_t(args.rdx >> 32)});
    }
    const auto index = kind == 7 || kind == 15 || kind == 16 ? 0x400u : 0u;
    return append_agc_packet(engine, args.rdi, std::array<uint32_t, 2>{0xc0004600, index | kind});
}
}
