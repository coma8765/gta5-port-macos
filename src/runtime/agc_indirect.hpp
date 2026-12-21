#pragma once
#include "runtime/agc_queue.hpp"
#include "runtime/agc_event.hpp"

#include <algorithm>
#include <stdexcept>

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1508-L1567
inline constexpr auto cx_indirect_nid = "ZvwO9euwYzc";
inline constexpr auto sh_indirect_nid = "-HOOCn0JY48";
inline constexpr auto cx_address_nid = "vcmNN+AAXnY";
inline constexpr auto sh_address_nid = "Qrj4c+61z4A";
inline constexpr auto cx_add_nid = "d-6uF9sZDIU";
inline constexpr auto sh_add_nid = "z2duB-hHQSM";
inline constexpr auto uc_indirect_nid = "hvUfkUIQcOE";
inline constexpr auto uc_address_nid = "6lNcCp+fxi4";
inline constexpr auto uc_add_nid = "vRoArM9zaIk";

namespace indirect {
inline bool binding(const loader::Binding& b, uint64_t trap, const char* nid) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(b, trap, "libSceAgc.prx", nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// DcbState/src/Registers.cpp:27-51, Command/src/Packet.cpp:309-328,
// Patch/src/IndirectRegisters.cpp:12-35 and tests/RegisterCommands.cpp:211-252.
inline constexpr uint32_t cx = 0xc0039f00, sh = 0xc0036300, uc = 0xc0036400;
using Packet = std::array<uint32_t, 5>;

inline Packet encode(const cpu::Registers& args, uint32_t header) {
    // The list may still be a placeholder. Only encode its address here.
    if (args.rdx > UINT32_MAX) throw std::runtime_error("unsupported_agc_indirect_count");
    if (!args.rsi && args.rdx) throw std::runtime_error("unsupported_agc_indirect_address");
    return Packet{
        header, uint32_t(args.rsi) & ~3u, uint32_t(args.rsi >> 32),
        0x80000000u, uint32_t(args.rdx) & 0x3fffu};
}

inline uint64_t emit(cpu::Engine& engine, const cpu::Registers& args, uint32_t header) {
    return append_agc_packet(engine, args.rdi, encode(args, header));
}

inline Packet checked_packet(cpu::Engine& engine, uint64_t command, uint32_t header,
                             agc_queue_detail::Destination destination = agc_queue_detail::Destination::gpu) {
    std::array<uint8_t, sizeof(Packet)> bytes{};
    if (!command || command % 4 || command > UINT64_MAX - bytes.size() ||
        (destination != agc_queue_detail::Destination::guest_recording && !engine.gpu_readable(command, bytes.size())) ||
        engine.memory().read(command, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_indirect_packet");
    const auto words = std::bit_cast<Packet>(bytes);
    if (words[0] != header || words[3] != 0x80000000u || words[4] > 0x3fff)
        throw std::runtime_error("invalid_agc_indirect_packet");
    return words;
}

// Guest execution resumes between the address patch, table copy and count
// update. Recheck the complete pointer and count before either mutation.
inline void verify_list(cpu::Engine& engine, uint64_t packet, uint32_t header,
                        uint64_t table, uint64_t count) {
    const auto words = checked_packet(engine, packet, header);
    if ((uint64_t(words[2]) << 32 | words[1]) != table || words[4] != count)
        throw std::runtime_error("changed_register_list");
}

// A copy writes at the published count. Until its add returns, even a
// different wrapper targeting this list would overwrite those same bytes.
inline void verify_copy(cpu::Engine& engine, uint64_t packet, uint32_t header,
                        uint64_t table, uint64_t count, uint64_t pending) {
    if (pending) throw std::runtime_error("pending_register_copy");
    verify_list(engine, packet, header, table, count);
}

inline uint64_t address(cpu::Engine& engine, const cpu::Registers& args, uint32_t header,
                        agc_queue_detail::Destination destination = agc_queue_detail::Destination::gpu) {
    checked_packet(engine, args.rdi, header, destination);
    if (!args.rsi || args.rsi % 4) throw std::runtime_error("unsupported_agc_indirect_address");
    const auto bytes = std::bit_cast<std::array<uint8_t, 8>>(args.rsi);
    if (engine.memory().write(args.rdi + 4, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("agc_packet_unwritable");
    return 0;
}

inline uint64_t add(cpu::Engine& engine, const cpu::Registers& args, uint32_t header,
                    agc_queue_detail::Destination destination = agc_queue_detail::Destination::gpu) {
    const auto words = checked_packet(engine, args.rdi, header, destination);
    if (args.rsi > 0x3fff - words[4]) throw std::runtime_error("unsupported_agc_indirect_count");
    const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(words[4] + uint32_t(args.rsi));
    if (engine.memory().write(args.rdi + 16, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("agc_packet_unwritable");
    return 0;
}
}

inline bool cx_indirect_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, cx_indirect_nid);
}
inline bool cx_address_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, cx_address_nid);
}
inline bool cx_add_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, cx_add_nid);
}
inline uint64_t agc_cx_indirect(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::emit(engine, args, indirect::cx);
}
inline uint64_t agc_cx_address(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::address(engine, args, indirect::cx);
}
inline uint64_t agc_cx_add(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::add(engine, args, indirect::cx);
}

inline bool sh_indirect_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, sh_indirect_nid);
}
inline bool sh_address_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, sh_address_nid);
}
inline bool sh_add_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, sh_add_nid);
}
inline uint64_t agc_sh_indirect(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::emit(engine, args, indirect::sh);
}
inline uint64_t agc_sh_address(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::address(engine, args, indirect::sh);
}
inline uint64_t agc_sh_add(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::add(engine, args, indirect::sh);
}

inline bool uc_indirect_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, uc_indirect_nid);
}
inline bool uc_address_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, uc_address_nid);
}
inline bool uc_add_binding(const loader::Binding& b, uint64_t trap) {
    return indirect::binding(b, trap, uc_add_nid);
}
inline uint64_t agc_uc_indirect(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::emit(engine, args, indirect::uc);
}
inline uint64_t agc_uc_address(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::address(engine, args, indirect::uc);
}
inline uint64_t agc_uc_add(cpu::Engine& engine, const cpu::Registers& args) {
    return indirect::add(engine, args, indirect::uc);
}

enum class ListSplit { none, surface, interpolants, after_static };

// The restart closes a live CX prefix. The address patch that follows
// must move the empty list from that same page to the next allocation.
// Both offsets are measured down from the top of the DCB.
struct SplitLayout {
    uint64_t capacity, count, previous_page, new_page;
    static constexpr SplitLayout for_call(ListSplit split) {
        switch (split) {
        case ListSplit::surface: return {100, 94, 0x1000, 0x4600};
        case ListSplit::interpolants: return {54, 27, 0x4600, 0x5800};
        // Fourteen descriptor blocks now separate the two CX pages.
        case ListSplit::after_static: return {34, 27, 0x5800, 0x8400};
        default: throw std::runtime_error("invalid_surface_split");
        }
    }
};

struct RegisterList {
    uint64_t packet{}, table{}, count{}, pending{}, capacity{512};
    bool drawn{};

    uint64_t relocate_surface(cpu::Engine& engine, const cpu::Registers& args,
                              uint64_t top, uint64_t tail, uint64_t cursor,
                              ListSplit split = ListSplit::surface) {
        constexpr uint64_t page = 4096;
        const auto layout = SplitLayout::for_call(split);
        const auto remaining = layout.capacity - layout.count;
        if (drawn || count || pending || capacity != remaining || top < layout.new_page ||
            table != top - layout.previous_page + page - remaining * 8 ||
            tail != top - layout.new_page || args.rsi != tail ||
            packet != args.rdi || cursor < sizeof(indirect::Packet) ||
            packet != cursor - sizeof(indirect::Packet) || tail < cursor ||
            !engine.gpu_readable(tail, page))
            throw std::runtime_error("invalid_surface_relocation");
        indirect::verify_list(engine, packet, indirect::cx, table, 0);
        const auto result = agc_cx_address(engine, args);
        table = tail;
        capacity = page / 8;
        return result;
    }

    bool surface_committed(cpu::Engine& engine, uint64_t dcb, uint64_t base, uint64_t cursor,
                           const SurfaceSyncCursor& sync) const {
        if (drawn || count != 16 || pending || capacity != 512 ||
            cursor < sizeof(indirect::Packet) || packet != cursor - sizeof(indirect::Packet) ||
            !sync.matches(engine, dcb, base, cursor, table) ||
            table != base + 4 * 1024 * 1024 - (4 * 4096 + 3 * 512)) return false;
        indirect::verify_list(engine, packet, indirect::cx, table, count);
        return true;
    }

    uint64_t restart(cpu::Engine& engine, const cpu::Registers& args, uint32_t header,
                     uint64_t committed_end, ListSplit split = ListSplit::none) {
        std::array<uint8_t, 8> cursor{};
        if (!committed_end || args.rdi > UINT64_MAX - 23 ||
            engine.memory().read(args.rdi + 16, cursor) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(cursor) != committed_end)
            throw std::runtime_error("changed_restart_cursor");
        const bool closing = split != ListSplit::none;
        if (closing) {
            const auto layout = SplitLayout::for_call(split);
            if (header != indirect::cx || capacity != layout.capacity || count != layout.count)
                throw std::runtime_error("invalid_surface_split");
            if (split == ListSplit::after_static) {
                constexpr uint64_t size = 4 * 1024 * 1024;
                const auto offset = size - layout.previous_page + (512 - capacity) * 8;
                if (table <= offset || table - offset > UINT64_MAX - size)
                    throw std::runtime_error("invalid_static_split_owner");
                const auto base = table - offset;
                const auto tail = base + size - layout.new_page + 4096;
                if (packet < base || packet > committed_end || committed_end - packet < sizeof(indirect::Packet) ||
                    !valid_command_buffer(engine, args.rdi, base, committed_end, false, tail))
                    throw std::runtime_error("invalid_static_split_owner");
            }
        }
        if (drawn == closing || pending || !count || count >= capacity || capacity > 512 ||
            !table || table > UINT64_MAX - 8 * capacity || args.rsi != table + 8 * count ||
            args.rdx || !engine.gpu_readable(table, capacity * 8))
            throw std::runtime_error("invalid_register_restart");
        indirect::verify_list(engine, packet, header, table, count);
        const auto start = indirect::emit(engine, args, header);
        capacity -= count;
        table = args.rsi;
        packet = start;
        count = 0;
        drawn = false;
        return packet;
    }
};

// Hold each nested bind's active register pairs through the direct pixel
// reservation and the guest's subsequent payload lookup.
struct InterpolantPage {
    enum class Layout { fresh, sampled, post_clear, after_static, continuation };
    struct Extent {
        uint32_t prefix, count, descriptors, payload_words;
    };

    static constexpr Extent extent(Layout kind) {
        // The last 32 entries are interpolants. After clear, 164 surface
        // entries, two state pairs and nine shader pairs precede them.
        switch (kind) {
        case Layout::continuation: break; // The preceding lists determine both extents.
        case Layout::after_static: return {0, 32, 0, 20};
        case Layout::fresh: return {0, 32, 0, 16};
        case Layout::sampled: return {35, 59, 1, 16};
        case Layout::post_clear: return {268, 207, 13, 20};
        }
        throw std::runtime_error("invalid_interpolant_layout");
    }

    uint64_t end{}, table{}, cx_packet{}, sh_table{};
    Layout layout{};
    std::array<uint8_t, 207 * 8> pairs{};
    std::array<uint8_t, 18 * 8> shader_pairs{};

    bool accepts_payload(uint64_t words) const {
        if (layout == Layout::continuation) return words == 16 || words == 20 || words == 28 || words == 30;
        return words == extent(layout).payload_words;
    }

    // A same-page restart appends to both published lists. Unlike a split,
    // the new CX header precedes the surface synchronization and the SH
    // header closes the sequence. The caller retains the original draw.
    bool publish_continuation(cpu::Engine& engine, const RegisterList& cx, const RegisterList& sh,
                              uint64_t cursor, uint64_t page, uint64_t tail,
                              const RegisterList& prior_cx, const RegisterList& prior_sh) {
        constexpr auto header = sizeof(indirect::Packet);
        auto follows = [&](const RegisterList& list, const RegisterList& prior, size_t limit) {
            return prior.drawn && !prior.pending && prior.count && prior.count < prior.capacity &&
                   prior.capacity <= 512 && prior.table && prior.table <= UINT64_MAX - prior.capacity * 8 &&
                   prior.packet && prior.packet < cx.packet && cx.packet - prior.packet >= header &&
                   !list.drawn && !list.pending && list.count && list.count <= limit &&
                   list.table == prior.table + prior.count * 8 && list.capacity == prior.capacity - prior.count &&
                   list.count <= list.capacity && engine.gpu_readable(list.table, list.count * 8);
        };
        if (end || !tail || tail > page || cursor > tail || cursor < header || sh.packet != cursor - header ||
            cx.packet >= sh.packet || sh.packet - cx.packet < header ||
            !follows(cx, prior_cx, pairs.size() / 8) || !follows(sh, prior_sh, shader_pairs.size() / 8) ||
            page > UINT64_MAX - 4096 || prior_cx.table != page + (512 - prior_cx.capacity) * 8 ||
            prior_sh.table < page + 4096 || cx.count < extent(Layout::fresh).count) return false;
        indirect::verify_list(engine, cx.packet, indirect::cx, cx.table, cx.count);
        indirect::verify_list(engine, sh.packet, indirect::sh, sh.table, sh.count);
        if (engine.memory().read(cx.table, std::span(pairs).first(cx.count * 8)) != cpu::CopyResult::ok ||
            engine.memory().read(sh.table, std::span(shader_pairs).first(sh.count * 8)) != cpu::CopyResult::ok)
            return false;
        end = cursor;
        table = tail;
        cx_packet = cx.packet;
        sh_table = sh.table;
        layout = Layout::continuation;
        active_cx = cx;
        active_sh = sh;
        return true;
    }

    bool publish(cpu::Engine& engine, const RegisterList& cx, uint64_t cursor, uint64_t page,
                 Layout kind = Layout::fresh, const RegisterList* sh = nullptr) {
        constexpr auto packet_size = sizeof(indirect::Packet);
        if (kind == Layout::continuation) return false;
        const auto [prefix, count, descriptors, words] = extent(kind);
        const auto reserved = descriptors * 512;
        if (end || page <= reserved || page > UINT64_MAX - 4096 || cursor < packet_size ||
            cursor > page - reserved ||
            ((kind == Layout::fresh || kind == Layout::after_static) ? cx.packet != cursor - packet_size : cx.packet >= cursor - packet_size) ||
            cx.drawn || cx.pending || cx.count != count || cx.capacity != 512 - prefix ||
            cx.table != page + prefix * 8 || !engine.gpu_readable(page, 4096)) return false;
        indirect::verify_list(engine, cx.packet, indirect::cx, cx.table, count);
        if (kind == Layout::post_clear || kind == Layout::after_static) {
            // A split places the new CX packet immediately after SH.
            // Without a split the original CX packet still precedes SH.
            const bool split = kind == Layout::after_static;
            const auto top_offset = SplitLayout::for_call(split ? ListSplit::after_static :
                                                          ListSplit::interpolants).new_page;
            const auto expected = split ? 6u : 18u;
            // The preceding draws published 144 SH pairs. A matching
            // packet and capacity at a different offset cannot replace them.
            if (!sh || (split && sh->capacity != 512 - 144) ||
                sh->drawn || sh->pending || sh->count != expected ||
                sh->capacity < expected || sh->capacity > 512 ||
                sh->packet > cursor - packet_size ||
                (split ? sh->packet + packet_size != cx.packet : sh->packet != cx.packet + packet_size) ||
                page > UINT64_MAX - top_offset ||
                sh->table != page + top_offset - 4096 - sh->capacity * 8 ||
                !engine.gpu_readable(sh->table, expected * 8)) return false;
            indirect::verify_list(engine, sh->packet, indirect::sh, sh->table, sh->count);
            if (engine.memory().read(sh->table, std::span(shader_pairs).first(expected * 8)) != cpu::CopyResult::ok)
                return false;
            sh_table = sh->table;
        }
        if (engine.memory().read(cx.table, std::span(pairs).first(count * 8)) != cpu::CopyResult::ok)
            return false;
        end = cursor;
        table = page - reserved;
        cx_packet = cx.packet;
        layout = kind;
        return true;
    }

    bool matches(cpu::Engine& engine, const RegisterList& cx, uint64_t dcb, uint64_t base,
                 uint64_t cursor, bool reserved, const RegisterList* sh = nullptr) const {
        if (layout == Layout::continuation) {
            if (!sh || !end || cx_packet < base || cursor < end ||
                !valid_command_buffer(engine, dcb, base, cursor, reserved, table)) return false;
            if (reserved) {
                const auto bytes = cursor - end;
                if (bytes < 8 || bytes % 4 || !accepts_payload(bytes / 4 - 2)) return false;
                std::array<uint8_t, 8> raw{};
                const auto header = 0xc0007600u | (uint32_t(bytes / 4 - 2) << 16);
                if (engine.memory().read(end, raw) != cpu::CopyResult::ok ||
                    std::bit_cast<std::array<uint32_t, 2>>(raw) != std::array{header, 12u}) return false;
            } else if (cursor != end) return false;
            auto unchanged = [&](const RegisterList& list, const RegisterList& saved, uint32_t type,
                                 const auto& original) {
                if (list.drawn || list.pending || list.packet != saved.packet || list.table != saved.table ||
                    list.count != saved.count || list.capacity != saved.capacity ||
                    !engine.gpu_readable(list.table, list.count * 8)) return false;
                indirect::verify_list(engine, list.packet, type, list.table, list.count);
                std::array<uint8_t, sizeof(original)> live;
                return engine.memory().read(list.table, std::span(live).first(list.count * 8)) == cpu::CopyResult::ok &&
                       std::equal(live.begin(), live.begin() + list.count * 8, original.begin());
            };
            return unchanged(cx, active_cx, indirect::cx, pairs) && unchanged(*sh, active_sh, indirect::sh, shader_pairs);
        }
        auto live = InterpolantPage{};
        const auto spec = extent(layout);
        const auto bytes = reserved ? (spec.payload_words + 2) * sizeof(uint32_t) : 0;
        const auto offset = spec.descriptors * 512;
        return end && end <= UINT64_MAX - bytes && cursor == end + bytes &&
               valid_command_buffer(engine, dcb, base, cursor, reserved, table) &&
               cx.packet == cx_packet && cx_packet >= base && table <= UINT64_MAX - offset &&
               live.publish(engine, cx, end, table + offset, layout, sh) &&
               live.pairs == pairs && live.sh_table == sh_table && live.shader_pairs == shader_pairs;
    }

private:
    RegisterList active_cx{}, active_sh{};
};
}
