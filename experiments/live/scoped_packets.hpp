#pragma once
#include "runtime/agc_event.hpp"
#include "runtime/agc_scratch.hpp"
#include "scoped_append.hpp"
#include <vector>

namespace ps5::runtime::live_profile {
// AnyPS5 7251c7a8, libSceAgc/DcbFlow/src/Sync.cpp, sceAgcDcbEventWrite.
// Encode only. Addressed events do not access their destination at record time.
struct ScopedEventPacket { std::array<uint32_t, 4> words; uint32_t size; };
inline ScopedEventPacket scoped_event_packet(const cpu::Registers& args) {
    const uint32_t kind = static_cast<uint8_t>(args.rsi);
    if (kind > 0x3f) throw std::runtime_error("invalid_agc_event_type");
    if (kind == 0x38 || kind == 0x39) {
        if (!args.rdx || (args.rdx & 7)) throw std::runtime_error("invalid_agc_event_address");
        return {{
            0xc0024600, 0x100u | kind, uint32_t(args.rdx), uint32_t(args.rdx >> 32)}, 4};
    }
    const auto index = kind == 7 || kind == 15 || kind == 16 ? 0x400u : 0u;
    return {{0xc0004600, index | kind}, 2};
}

inline uint64_t scoped_event_write(cpu::Engine& engine, const cpu::Registers& args) {
    const auto plan = scoped_event_packet(args);
    return append_agc_packet(engine, args.rdi, std::span(plan.words).first(plan.size), 0);
}

// AnyPS5 7251c7a8, libSceAgc/Command/src/Packet.cpp, WriteNop.
// The count includes the header. A single word has a special encoding.
inline std::vector<uint32_t> scoped_nop_words(const cpu::Registers& args) {
    const auto count = uint32_t(args.rsi);
    if (!count || count > 0x4001) throw std::runtime_error("invalid_agc_nop_count");
    std::vector<uint32_t> words(count, 0);
    words[0] = count == 1 ? 0xffff1000u : (0xc0001000u | ((count - 2u) << 16));
    return words;
}

inline uint64_t scoped_nop(cpu::Engine& engine, const cpu::Registers& args,
                           ScopedStackBounds stack = {}) {
    return scoped_append(engine, args, scoped_nop_words(args), stack);
}

inline auto scoped_release_words(cpu::Engine& engine, const cpu::Registers& args, ScopedStackBounds stack) {
    check_scoped_stack(args.rsp, 48 + sizeof(uint32_t), stack);
    return agc_release_words(engine, args);
}

inline uint64_t scoped_release_mem(cpu::Engine& engine, const cpu::Registers& args,
                                   ScopedStackBounds stack = {}) {
    return scoped_append(engine, args, scoped_release_words(engine, args, stack), stack);
}
}
