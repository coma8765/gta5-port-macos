#pragma once
#include "runtime/agc_queue.hpp"
#include "runtime/agc_update_guards.hpp"
#include "runtime/agc_sampler_profile.hpp"
#include "gpu/commands.hpp"
#include <vector>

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

// Each draw owns a suffix of the same register pages. Static draws clone
// the prior views. A streamed draw replaces them with its own bindings.
template<size_t Pairs, size_t Prefix, size_t TailOffset, size_t SourceOffset, size_t EntryOffset,
         size_t ConfigPairs = 4, uint32_t First = 0, uint32_t Count = 6>
struct PublishedDraw {

    uint64_t packet{}, entry{}, tail{};
    std::array<uint8_t, 32> views{};

    RegisterSnapshot<Pairs * 8> context{};
    RegisterSnapshot<6 * 8> shader{};
    RegisterSnapshot<ConfigPairs * 8> config{};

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

    // The state pair and pixel shader append two and nine entries before
    // the SH restart. The old SH and UC lists must still own their ranges.
    bool accepts_shader_restart(uint64_t cursor, uint64_t end, const RegisterList& cx,
                                const RegisterList& sh, const RegisterList& uc) const {
        return end >= sizeof(indirect::Packet) && cursor == end &&
               accepts_restart(cursor, end, published_cx, sh, uc, false) &&
               !cx.drawn && !cx.pending && cx.count == 11 && cx.count <= cx.capacity &&
               cx.table == published_cx.table + context.bytes.size() &&
               cx.capacity == published_cx.capacity - published_cx.count &&
               cx.packet == end - sizeof(indirect::Packet);
    }

    // Freeze the active ranges while the checked draw is still paused.
    // Headers alone cannot detect edits to a value between two callbacks.
    bool pin(cpu::Engine& engine, uint64_t base, const RegisterList& cx,
             const RegisterList& sh, const RegisterList& uc) {
        if (!base || base > UINT64_MAX - 0x400000 || context.source ||
            cx.pending || sh.pending || uc.pending || cx.count != Pairs || sh.count != 6 || uc.count != ConfigPairs)
            return false;
        const auto top = base + 0x400000;
        if (tail != top - TailOffset || entry != top - EntryOffset || cx.table != top - 0x8400 + Prefix * 8 ||
            uc.table != entry - (ConfigPairs - 1) * 8 || sh.table < top - 8192 ||
            sh.table > top - 4096 - shader.bytes.size() || sh.table % 8) return false;
        return context.pin(engine, cx.table) && shader.pin(engine, sh.table) && config.pin(engine, uc.table);
    }

    bool intact(cpu::Engine& engine, uint64_t base, uint64_t end, const RegisterList& cx,
                const RegisterList& sh, const RegisterList& uc) const {
        if (!base || base > UINT64_MAX - 0x400000 || packet < base || packet % 4 ||
            end < packet || end - packet != 12 || end > tail ||
            tail != base + 0x400000 - TailOffset || entry != base + 0x400000 - EntryOffset ||
            cx.count != Pairs || sh.count != 6 || uc.count != ConfigPairs || cx.pending || sh.pending || uc.pending ||
            !context.matches(engine, cx.table) || !shader.matches(engine, sh.table) ||
            !config.matches(engine, uc.table)) return false;
        std::array<uint8_t, 12> draw{};
        std::array<uint8_t, 8> pair{};
        decltype(views) current{};
        auto& memory = engine.memory();
        return memory.read(packet, draw) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint32_t, 3>>(draw) ==
                   std::array<uint32_t, 3>{0xc0012d00, Count, 2} &&
               memory.read(entry, pair) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(pair) == ((uint64_t{First} << 32) | 0x24a) &&
               memory.read(tail, current) == cpu::CopyResult::ok && current == views &&
               (!SourceOffset || (memory.read(tail + SourceOffset, current) == cpu::CopyResult::ok && current == views));
    }
};

using StaticDrawSync = PublishedDraw<35, 0, 0x8600, 512 + 4096, 0x2d78>;
using InputDrawSync = PublishedDraw<62, 35, 0x8880, 512 + 128, 0x2d78 - 4 * 8>;
using RestoredDrawSync = PublishedDraw<45, 97, 0x8a80, 0, 0x2d78 - 7 * 8, 3,
                                       gpu::restored_stream_first, gpu::restored_stream_count>;

// Only a checked register add may extend a published list. Compare the
// entire old range before accepting its new suffix, including at submit.
struct PublishedList {
    explicit PublishedList(uint32_t type) : header(type) {}
    RegisterList list{};
    std::array<uint8_t, RegisterList{}.capacity * 8> bytes{};

    auto data() const { return std::span(bytes).first(list.count * 8); }

    // A memcpy and its count update are separate guest callbacks. Save
    // the destination before resuming and keep the old header authoritative.
    bool copied(cpu::Engine& engine, const RegisterList& active) {
        if (!list.packet || list.pending || !active.pending || active.drawn ||
            !same_storage(active) || active.count != list.count || active.count > active.capacity ||
            active.pending > active.capacity - active.count || !retained(engine)) return false;
        const auto offset = list.count * 8;
        auto suffix = std::span(bytes).subspan(offset, active.pending * 8);
        if (engine.memory().read(list.table + offset, suffix) != cpu::CopyResult::ok) return false;
        list.pending = active.pending;
        return true;
    }

    bool extend(cpu::Engine& engine, const RegisterList& active) {
        if (!active.packet || !active.table || active.pending || active.drawn ||
            active.count <= list.count || active.capacity < active.count ||
            active.capacity > bytes.size() / 8 || active.table > UINT64_MAX - active.capacity * 8)
            return false;
        if (list.packet && (!same_storage(active) || active.count - list.count != list.pending ||
                            !unchanged(engine))) return false;
        indirect::verify_list(engine, active.packet, header, active.table, active.count);
        if (!list.packet && engine.memory().read(active.table, std::span(bytes).first(active.count * 8))
                                != cpu::CopyResult::ok) return false;
        list = active;
        return true;
    }

    bool retained(cpu::Engine& engine) const {
        const auto words = indirect::checked_packet(engine, list.packet, header);
        return (uint64_t(words[2]) << 32 | words[1]) == list.table &&
               words[4] == list.count && unchanged(engine);
    }

private:
    uint32_t header;

    bool same_storage(const RegisterList& active) const {
        return active.packet == list.packet && active.table == list.table && active.capacity == list.capacity &&
               active.capacity <= bytes.size() / 8;
    }

    bool unchanged(cpu::Engine& engine) const {
        decltype(bytes) current;
        if (!list.count || list.count > bytes.size() / 8 || list.pending > bytes.size() / 8 - list.count)
            return false;
        auto live = std::span(current).first((list.count + list.pending) * 8);
        return engine.memory().read(list.table, live) == cpu::CopyResult::ok &&
               std::ranges::equal(std::span(bytes).first(live.size()), live);
    }
};

// The submit service can be the very next boundary. Keep the same
// snapshots alive until the DCB is reset, even after the update returns.
struct PublishedDraws {
    StaticDrawSync fixed{};
    InputDrawSync input{};
    RestoredDrawSync stream{};
    StreamDispatch compute{};
    // Keep incomplete work separate. Every completed group remains part
    // of this DCB until queue reset, including while the next one is built.
    std::optional<StreamDispatch> cycle_compute{};
    std::vector<StreamDispatch> completed_cycles{};

    // The phase holding the direct write ends before submission. Keep its
    // original bytes with the owning DCB until the same reset as the lists.
    static constexpr uint32_t pixel_words = 24;
    static constexpr size_t pixel_bytes = (pixel_words + 2) * sizeof(gpu::Word);
    struct PixelPacket {
        uint64_t buffer;
        RegisterSnapshot<pixel_bytes> snapshot;
        // Reporting only. Preserve the verified slot-seven selection with this packet.
        uint64_t owner{}, record{}, helper_return{};
    };
    std::vector<PixelPacket> pixels{};

    bool pixels_submitted(cpu::Engine& engine, uint64_t buffer, uint64_t base,
                          std::span<const gpu::Word> commands) const {
        const auto bytes = std::as_bytes(commands);
        for (const auto& pixel : pixels) {
            const auto& packet = pixel.snapshot;
            if (buffer != pixel.buffer || packet.source < base) return false;
            const auto offset = packet.source - base;
            if (offset % sizeof(gpu::Word) || offset > bytes.size() || pixel_bytes > bytes.size() - offset ||
                !packet.matches(engine, packet.source) ||
                std::memcmp(bytes.data() + offset, packet.bytes.data(), pixel_bytes) != 0) return false;
        }
        return true;
    }

    bool cycles_retained(cpu::Engine& engine, uint64_t base) const {
        return std::ranges::all_of(completed_cycles, [&](const auto& dispatch) {
            return dispatch.retained(engine, base);
        });
    }

    bool finish_cycle(cpu::Engine& engine, uint64_t base) {
        if (!cycle_compute || !cycle_compute->retained(engine, base) ||
            (!completed_cycles.empty() && cycle_compute->packet <= completed_cycles.back().packet))
            return false;
        completed_cycles.push_back(*cycle_compute);
        cycle_compute.reset();
        return true;
    }
    PublishedList context{indirect::cx}, shader{indirect::sh}, config{indirect::uc};

    // Only the final count update may see a copied, unpublished CX pair.
    // The underlying packet and bytes are rechecked by lists_retained.
    bool stream_primitive_lists(const RegisterList& cx, const RegisterList& sh,
                                const RegisterList& uc, bool adding) const {
        auto owns = [](const RegisterList& active, const RegisterList& saved,
                       uint64_t count, uint64_t pending) {
            return active.packet && active.packet == saved.packet && active.table == saved.table &&
                   active.capacity == saved.capacity && !active.drawn && !saved.drawn &&
                   active.count == count && saved.count == count &&
                   active.pending == pending && saved.pending == pending;
        };
        return cx.capacity > 114 && owns(cx, context.list, 114, adding) &&
               owns(sh, shader.list, 12, 0) && owns(uc, config.list, 3, 0);
    }

    bool lists_retained(cpu::Engine& engine) const {
        return (!context.list.packet || context.retained(engine)) &&
               (!shader.list.packet || shader.retained(engine)) &&
               (!config.list.packet || config.retained(engine));
    }

    bool ready(cpu::Engine& engine, uint64_t base) const try {
        return !context.list.pending && !shader.list.pending && !config.list.pending &&
               (!fixed.packet || fixed.retained(engine, base)) &&
               (!input.packet || input.retained(engine, base)) &&
               (!stream.packet || stream.retained(engine, base)) &&
               (!compute.packet || compute.retained(engine, base)) &&
               !cycle_compute && cycles_retained(engine, base) &&
               lists_retained(engine);
    } catch (const std::runtime_error&) {
        // Bad indirect headers leave only the diagnostic command snapshot.
        return false;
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

enum class DrawSource { initial, streamed, following, outer, restored };

inline uint64_t agc_draw_auto(cpu::Engine&, const cpu::Registers&, uint64_t, uint64_t);

inline uint64_t agc_draw_auto(cpu::Engine& engine, const cpu::Registers& args, uint64_t committed_cursor,
                              DrawSource source = DrawSource::initial) {
    const uint64_t count = source == DrawSource::initial ? 6 : source == DrawSource::streamed ? 24 :
                           source == DrawSource::outer ? 144 : source == DrawSource::restored ? gpu::restored_stream_count : 12;
    return agc_draw_auto(engine, args, committed_cursor, count);
}

inline uint64_t agc_draw_auto(cpu::Engine& engine, const cpu::Registers& args, uint64_t committed_cursor,
                              uint64_t count) {
    if (count > UINT32_MAX) throw std::runtime_error("unsupported_agc_auto_draw_count");
    std::array<uint8_t, 8> cursor{};
    if (!committed_cursor || args.rdi > UINT64_MAX - 23 ||
        engine.memory().read(args.rdi + 16, cursor) != cpu::CopyResult::ok ||
        std::bit_cast<uint64_t>(cursor) != committed_cursor)
        throw std::runtime_error("changed_draw_cursor");
    if (args.rsi != count || args.rdx != 0x40000000)
        throw std::runtime_error("unsupported_agc_auto_draw");
    // This modifier selects automatic indices with no initiator flags.
    return append_agc_packet(engine, args.rdi, std::array{0xc0012d00u, uint32_t(args.rsi), 2u});
}
}
