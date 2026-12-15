#pragma once
#include "runtime/agc_queue.hpp"
#include "gpu/commands.hpp"

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1469
inline constexpr auto draw_auto_nid = "Yw0jKSqop+E";
inline bool draw_auto_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", draw_auto_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// DcbDraw/src/DrawIndexed.cpp and Command/src/Draw.cpp (DrawInitiator).
inline bool after_register_packets(uint64_t base, uint64_t cursor, std::array<uint64_t, 3> packets) {
    if (!base || cursor < base || cursor % 4) return false;
    for (auto start : packets)
        if (start < base || start % 4 || start > cursor || cursor - start < 20) return false;
    return true;
}

// The post-draw flush reuses the earlier compute wrapper. Keep both
// the recorded vertex range and the draw packet pinned during the sync.
struct OuterDrawSync {
    uint64_t packet{}, entry{}, tail{};
    uint32_t tile{};

    bool intact(cpu::Engine& engine, uint64_t base, uint64_t end) const {
        if (!base || base > UINT64_MAX - 0x400000 || !packet || packet < base ||
            packet % 4 || end < packet || end - packet != 12 || end > tail ||
            tile >= gpu::outer_stream_limit || tail != base + 0x3fa200 - 512 * tile || entry < base + 0x3fd000 ||
            entry > base + 0x3fdff8 || entry % 8) return false;
        std::array<uint8_t, 12> bytes{};
        std::array<uint8_t, 8> pair{};
        return engine.memory().read(packet, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint32_t, 3>>(bytes) ==
                   std::array<uint32_t, 3>{0xc0012d00, 144, 2} &&
               engine.memory().read(entry, pair) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint32_t, 2>>(pair) ==
                   std::array<uint32_t, 2>{0x24a, gpu::outer_first(tile)};
    }
};

// The descriptor below the relocated CX page and its clone source
// above the page must stay identical while the guest flushes draw 19.
struct StaticDrawSync {
    uint64_t packet{}, entry{}, tail{};
    std::array<uint8_t, 32> views{};

    bool intact(cpu::Engine& engine, uint64_t base, uint64_t end) const {
        if (!base || base > UINT64_MAX - 0x400000 || packet < base || packet % 4 ||
            end < packet || end - packet != 12 || end > tail ||
            tail != base + 0x400000 - 0x8600 || entry != base + 0x400000 - 0x2d78) return false;
        std::array<uint8_t, 12> draw{};
        std::array<uint8_t, 8> pair{};
        decltype(views) current{};
        auto& memory = engine.memory();
        return memory.read(packet, draw) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint32_t, 3>>(draw) ==
                   std::array<uint32_t, 3>{0xc0012d00, 6, 2} &&
               memory.read(entry, pair) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(pair) == 0x24a &&
               memory.read(tail, current) == cpu::CopyResult::ok && current == views &&
               memory.read(tail + 512 + 4096, current) == cpu::CopyResult::ok && current == views;
    }
};

enum class DrawSource { initial, streamed, following, outer };

inline uint64_t agc_draw_auto(cpu::Engine& engine, const cpu::Registers& args, uint64_t committed_cursor,
                              DrawSource source = DrawSource::initial) {
    std::array<uint8_t, 8> cursor{};
    if (!committed_cursor || args.rdi > UINT64_MAX - 23 ||
        engine.memory().read(args.rdi + 16, cursor) != cpu::CopyResult::ok ||
        std::bit_cast<uint64_t>(cursor) != committed_cursor)
        throw std::runtime_error("changed_draw_cursor");
    const uint64_t count = source == DrawSource::initial ? 6 : source == DrawSource::streamed ? 24 :
                           source == DrawSource::outer ? 144 : 12;
    if (args.rsi != count || args.rdx != 0x40000000)
        throw std::runtime_error("unsupported_agc_auto_draw");
    // This modifier selects automatic indices with no initiator flags.
    return append_agc_packet(engine, args.rdi, std::array{0xc0012d00u, uint32_t(args.rsi), 2u});
}
}
