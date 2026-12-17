#pragma once
#include "runtime/agc_queue.hpp"
#include "runtime/agc_compute_guard.hpp"
#include "runtime/agc_scratch.hpp"

namespace ps5::runtime {
// Count only successful appends relative to the committed packet. Scratch
// construction uses a separate descriptor until the guest copies it back.
class SurfaceSyncCursor {
    uint64_t bytes{};

public:
    bool idle() const { return bytes == 0; }
    bool matches(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t start, uint64_t table) const {
        return start && table && start <= UINT64_MAX - bytes &&
               valid_command_buffer(engine, dcb, base, start + bytes, false, table);
    }

    void event_written() { bytes += 2 * sizeof(uint32_t); }
    void scratch_copied() { bytes += sizeof(scratch_words); }
    void acquired(bool range) {
        if (range) bytes += 8 * sizeof(uint32_t);
        else bytes = 0;
    }
};

// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1485
inline constexpr auto event_write_nid = "aJf+j5yntiU";
inline bool event_write_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", event_write_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// DcbFlow/src/Sync.cpp:31-44 and Command/src/Packet.cpp:40-43,238-246.
// Only the three observed addressless events. Event 16 uses event index 4.
inline constexpr std::array<uint32_t, 2> addressless_event_packet(uint32_t kind) {
    return {0xc0004600u, kind == 16 ? 0x410u : kind};
}

inline uint64_t agc_event_write(cpu::Engine& engine, const cpu::Registers& args) {
    if (args.rdx || (args.rsi != 16 && args.rsi != 46 && args.rsi != 44))
        throw std::runtime_error("unsupported_agc_event_write");
    return append_agc_packet(engine, args.rdi, addressless_event_packet(uint32_t(args.rsi)));
}
}
