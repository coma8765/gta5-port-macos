#pragma once
#include "runtime/agc_queue.hpp"
#include "runtime/agc_update_guards.hpp"
#include "runtime/agc_sampler_profile.hpp"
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

    RegisterSnapshot<35 * 8> context{};
    RegisterSnapshot<6 * 8> shader{};
    RegisterSnapshot<4 * 8> config{};

    // Global acquire advances the write cursor, but the draw still references
    // its original indirect packets even after new lists become active.
    uint64_t draw_end{};
    RegisterList published_cx{}, published_sh{}, published_uc{};

    void finish_flush(uint64_t end, const RegisterList& cx, const RegisterList& sh, const RegisterList& uc) {
        draw_end = end;
        published_cx = cx;
        published_sh = sh;
        published_uc = uc;
    }

    bool retained(cpu::Engine& engine, uint64_t base) const {
        if (!intact(engine, base, draw_end, published_cx, published_sh, published_uc)) return false;
        indirect::verify_list(engine, published_cx.packet, indirect::cx, published_cx.table, published_cx.count);
        indirect::verify_list(engine, published_sh.packet, indirect::sh, published_sh.table, published_sh.count);
        indirect::verify_list(engine, published_uc.packet, indirect::uc, published_uc.table, published_uc.count);
        return true;
    }

    // The next CX packet owns only the unused suffix. The old draw is
    // checked by retained() throughout the restart, copy, add and sync.
    bool accepts_restart(uint64_t cursor, uint64_t end, const RegisterList& cx,
                         const RegisterList& sh, const RegisterList& uc, bool syncing) const {
        auto closed = [](const RegisterList& list, const RegisterList& saved) {
            return list.drawn && !list.pending && list.packet == saved.packet && list.table == saved.table &&
                   list.count == saved.count && list.capacity == saved.capacity;
        };
        const auto& prior = published_cx;
        constexpr auto pairs = sizeof(SurfaceUpload::Pairs) / 8;
        if (!draw_end || cursor < draw_end || cursor > end || end > tail || prior.capacity > 512 ||
            prior.count > prior.capacity || prior.capacity - prior.count < pairs ||
            !closed(sh, published_sh) || !closed(uc, published_uc)) return false;
        if (cx.drawn) return !syncing && cursor == end && closed(cx, prior);
        return cx.packet == cursor && end - cursor == sizeof(indirect::Packet) &&
               cx.table == prior.table + context.bytes.size() && cx.capacity == prior.capacity - prior.count &&
               (syncing ? cx.count == pairs && !cx.pending : !cx.count && (!cx.pending || cx.pending == pairs));
    }

    // Freeze the active ranges while the checked draw is still paused.
    // Headers alone cannot detect edits to a value between two callbacks.
    bool pin(cpu::Engine& engine, uint64_t base, const RegisterList& cx,
             const RegisterList& sh, const RegisterList& uc) {
        if (!base || base > UINT64_MAX - 0x400000 || context.source ||
            cx.pending || sh.pending || uc.pending || cx.count != 35 || sh.count != 6 || uc.count != 4)
            return false;
        const auto top = base + 0x400000;
        if (tail != top - 0x8600 || entry != top - 0x2d78 || cx.table != tail + 512 ||
            uc.table != entry - 3 * 8 || sh.table < top - 8192 ||
            sh.table > top - 4096 - shader.bytes.size() || sh.table % 8) return false;
        return context.pin(engine, cx.table) && shader.pin(engine, sh.table) && config.pin(engine, uc.table);
    }

    bool intact(cpu::Engine& engine, uint64_t base, uint64_t end, const RegisterList& cx,
                const RegisterList& sh, const RegisterList& uc) const {
        if (!base || base > UINT64_MAX - 0x400000 || packet < base || packet % 4 ||
            end < packet || end - packet != 12 || end > tail ||
            tail != base + 0x400000 - 0x8600 || entry != base + 0x400000 - 0x2d78 ||
            cx.count != 35 || sh.count != 6 || uc.count != 4 || cx.pending || sh.pending || uc.pending ||
            !context.matches(engine, cx.table) || !shader.matches(engine, sh.table) ||
            !config.matches(engine, uc.table)) return false;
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

// The inner surface helper returns before synchronization. The target
// and its caller still own the outer frames through global acquire.
inline bool nested_restart_owner(const NestedSurface& prior, const NestedSurface& next,
                                 uint64_t dcb, uint64_t bias, const SamplerProfile& profile, uint32_t selector,
                                 auto word, bool syncing) {
    const auto sp = next.sp, storage = next.storage;
    if (!sp || sp > UINT64_MAX - 0x218 || prior.sp != sp || !bias || bias > UINT64_MAX - UINT32_MAX ||
        !profile.outer_return || !profile.queue || dcb != bias + profile.queue ||
        !storage || storage > UINT64_MAX - profile.target_slot - 7 || prior.storage != storage ||
        !prior.target || !next.target || !next.resume || next.resume != prior.resume || !next.parent_resume ||
        word(storage + profile.target_slot) != prior.target || word(sp + 0x108) >> 32 != selector ||
        word(sp + 0x178) != storage || word(sp + 0x180) != storage ||
        word(sp + 0x198) != sp + 0x218 || word(sp + 0x1a0) != bias + profile.outer_return) return false;
    if (!syncing) return valid_surface_frame(sp, dcb, 0, next, word);
    return word(sp + 0xf8) == sp + 0x128 && word(sp + 0x100) == next.resume &&
           word(sp + 0x110) == next.target && word(sp + 0x118) == storage &&
           word(sp + 0x128) == sp + 0x198 && word(sp + 0x130) == next.parent_resume;
}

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
