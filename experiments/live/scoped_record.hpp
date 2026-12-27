#pragma once

#include "profile.hpp"
#include "scoped_registers.hpp"
#include <optional>

namespace ps5::runtime::live_profile {
// Only record packets. No referenced register table, shader, or draw is
// considered executable until a submission consumer validates its inputs.
using RecordOperation = uint64_t (*)(cpu::Engine&, const cpu::Registers&);

template<uint32_t Header, unsigned Field>
inline uint64_t scoped_indirect(cpu::Engine& engine, const cpu::Registers& regs) {
    auto args = regs;
    if constexpr (Field == 0) {
        args.rdx = uint32_t(regs.rdx);
        return indirect::emit(engine, args, Header);
    } else if constexpr (Field == 1) {
        return indirect::address(engine, args, Header, agc_queue_detail::Destination::guest_recording);
    } else {
        args.rsi = uint32_t(regs.rsi);
        return indirect::add(engine, args, Header, agc_queue_detail::Destination::guest_recording);
    }
}

// AnyPS5 7251c7a8 libSceAgc/Cb/src/Dispatch.cpp, Command/src/Draw.cpp,
// DcbFlow/src/Control.cpp and DcbDraw/src/Instancing.cpp.
namespace scoped_record_detail {
inline auto dispatch(const cpu::Registers& r) {
    return std::array<uint32_t, 5>{
        0xc0031500, uint32_t(r.rsi), uint32_t(r.rdx), uint32_t(r.rcx), (uint32_t(r.r8) & 0xa038u) | 0x41u};
}

inline auto draw_auto(const cpu::Registers& r) {
    const auto flags = r.rdx & (1ull << 32) ? 0u : (uint32_t(r.rdx) >> 3) & 0x20u;
    return std::array<uint32_t, 3>{0xc0012d00, uint32_t(r.rsi), flags | 2};
}

inline auto reset_queue(const cpu::Registers& r) {
    if (uint32_t(r.rsi) > 0xfff || uint32_t(r.rdx) > 0xf)
        throw std::runtime_error("unsupported_agc_reset_queue");
    return std::array<uint32_t, 2>{0xc0001200, uint32_t(r.rdx)};
}

inline auto instances(const cpu::Registers& r) {
    return std::array<uint32_t, 2>{0xc0002f00, uint32_t(r.rsi)};
}
}

inline uint64_t scoped_dispatch_packet(cpu::Engine& engine, const cpu::Registers& r) {
    return append_agc_packet(engine, r.rdi, scoped_record_detail::dispatch(r));
}

inline uint64_t scoped_draw_auto(cpu::Engine& engine, const cpu::Registers& r) {
    return append_agc_packet(engine, r.rdi, scoped_record_detail::draw_auto(r));
}

inline uint64_t scoped_reset_queue(cpu::Engine& engine, const cpu::Registers& r) {
    return append_agc_packet(engine, r.rdi, scoped_record_detail::reset_queue(r));
}

inline RecordOperation scoped_record_operation(uint64_t pc, std::string_view nid) {
    struct Entry { uint64_t offset; std::string_view nid; RecordOperation op; };
    static constexpr Entry entries[]{
        {154, reset_queue_nid, scoped_reset_queue},
        {158, cx_indirect_nid, scoped_indirect<indirect::cx, 0>},
        {160, cx_address_nid, scoped_indirect<indirect::cx, 1>},
        {162, cx_add_nid, scoped_indirect<indirect::cx, 2>},
        {164, sh_indirect_nid, scoped_indirect<indirect::sh, 0>},
        {166, sh_address_nid, scoped_indirect<indirect::sh, 1>},
        {168, sh_add_nid, scoped_indirect<indirect::sh, 2>},
        {172, uc_indirect_nid, scoped_indirect<indirect::uc, 0>},
        {174, uc_address_nid, scoped_indirect<indirect::uc, 1>},
        {176, uc_add_nid, scoped_indirect<indirect::uc, 2>},
        {220, compute_dispatch_nid, scoped_dispatch_packet},
        {222, draw_auto_nid, scoped_draw_auto}
    };
    for (auto& e : entries)
        if (pc == user_trap + e.offset && nid == e.nid) return e.op;
    return nullptr;
}

// AnyPS5 7251c7a8 DcbState/src/ContextState.cpp. A Reserve followed by
// several packets is one growth boundary. Other WriteNops allocate separately.
struct ScopedContextWords {
    std::array<uint32_t, 32> words{};
    std::array<uint32_t, 4> groups{};
    size_t size{};
};

template<size_t N>
inline ScopedContextWords scoped_single_group(const std::array<uint32_t, N>& packet) {
    ScopedContextWords result{};
    static_assert(N && N <= result.words.size());
    std::copy(packet.begin(), packet.end(), result.words.begin());
    result.groups[0] = N;
    result.size = N;
    return result;
}

inline ScopedContextWords scoped_indirect_words(const cpu::Registers& regs, uint32_t header) {
    if (header != indirect::cx && header != indirect::sh && header != indirect::uc)
        throw std::runtime_error("invalid_agc_indirect_packet");
    auto args = regs;
    args.rdx = uint32_t(regs.rdx);
    return scoped_single_group(indirect::encode(args, header));
}

inline std::optional<ScopedContextWords> scoped_fixed_words(std::string_view nid, const cpu::Registers& regs) {
    if (nid == cx_indirect_nid) return scoped_indirect_words(regs, indirect::cx);
    if (nid == sh_indirect_nid) return scoped_indirect_words(regs, indirect::sh);
    if (nid == uc_indirect_nid) return scoped_indirect_words(regs, indirect::uc);
    if (nid == reset_queue_nid) return scoped_single_group(scoped_record_detail::reset_queue(regs));
    if (nid == compute_dispatch_nid) return scoped_single_group(scoped_record_detail::dispatch(regs));
    if (nid == draw_auto_nid) return scoped_single_group(scoped_record_detail::draw_auto(regs));
    // instances_nid belongs to the fallback catalog, which includes other providers.
    if (nid == "tSBxhAPyytQ") return scoped_single_group(scoped_record_detail::instances(regs));
    return std::nullopt;
}

inline ScopedContextWords scoped_context_words(uint32_t op) {
    if (op > 3) throw std::runtime_error("invalid_agc_context_operation");
    if (op == 1) return {{0xc0012800, 0, 0x80018001, 0xc0001200, 1}, {5}, 5};
    ScopedContextWords result{};
    auto& [words, groups, n] = result;
    size_t group = 0;
    auto pad = [&](unsigned count) {
        words[n] = 0xc0001000u | ((count - 2) << 16);
        n += count;
        groups[group] += count;
    };
    if (op == 2) { pad(3); ++group; }
    pad(5);
    if (op) {
        pad(8);
        pad(9);
        ++group;
        if (op == 3) { pad(3); ++group; }
        pad(2);
        if (op == 3) { ++group; pad(5); }
    }
    words[0] |= 0x68;
    words[1] = op;
    return result;
}

// Fixed buffers retain the all-or-nothing append contract.
inline uint64_t scoped_context_state(cpu::Engine& engine, const cpu::Registers& r) {
    const auto plan = scoped_context_words(uint32_t(r.rsi));
    return append_agc_packet(engine, r.rdi, std::span(plan.words).first(plan.size), 0);
}

class ScopedContextOp {
    ScopedContextWords plan_{};
    size_t group_{}, offset_{};
    uint64_t first_{};
    std::optional<scoped_detail::RegisterRange> range_;
    ScopedStackBounds stack_{};
    uint64_t rsp_{};

    uint64_t append_range(cpu::Engine& engine) {
        first_ = append_agc_packet(engine, dcb, range_->words, range_->preserved);
        offset_ = plan_.size;
        return first_;
    }

public:
    uint64_t dcb{}, callback{}, user{};
    uint32_t requested{};

    void begin_range(cpu::Engine& engine, const cpu::Registers& r, ScopedStackBounds stack, uint32_t header) {
        begin_packet(r, stack, scoped_detail::prepare_range(engine, r, header));
    }

    // Keep the encoded packet alive across a guest allocator callback. As
    // with register ranges, only the checked temporary stack ABI may use
    // non-GPU storage, and that temporary descriptor can never grow.
    void begin_packet(const cpu::Registers& r, ScopedStackBounds stack, scoped_detail::RegisterRange range) {
        if (range.words.empty() || range.words.size() > 0x4001 || range.preserved > 0x4001 - range.words.size())
            throw std::runtime_error("invalid_agc_record_plan");
        *this = ScopedContextOp{};
        dcb = r.rdi;
        stack_ = stack;
        rsp_ = r.rsp;
        plan_.size = plan_.groups[0] = range.size();
        range_ = std::move(range);
    }
    void begin(const cpu::Registers& r) {
        begin(r.rdi, scoped_context_words(uint32_t(r.rsi)));
    }
    void begin(uint64_t descriptor, const ScopedContextWords& plan) {
        size_t count = 0;
        for (auto n : plan.groups) {
            if (count == plan.size && !n) continue;
            if (!n || n > plan.words.size() - count)
                throw std::runtime_error("invalid_agc_record_plan");
            count += n;
        }
        if (!count || count != plan.size) throw std::runtime_error("invalid_agc_record_plan");
        *this = ScopedContextOp{};
        plan_ = plan;
        dcb = descriptor;
    }

    // The guest allocator can record commands itself. Reserve the entire
    // nested operation at once so it cannot partially append before needing
    // a second callback. Never replace the thread's pending continuation.
    uint64_t record_in_callback(cpu::Engine& engine) {
        if (!plan_.size || offset_ || requested) throw std::runtime_error("invalid_agc_context_resume");
        if (range_) return advance(engine, false, false);
        std::array<uint8_t, sizeof(plan_.words)> prior{}, packet{};
        const auto words = std::span(plan_.words).first(plan_.size);
        first_ = agc_queue_detail::append(engine, dcb, words, std::span(prior).first(words.size_bytes()),
            std::span(packet).first(words.size_bytes()), agc_queue_detail::Destination::guest_recording);
        offset_ = plan_.size;
        return first_;
    }

    // Command/src/Packet.cpp Reserve and Allocate. The caller checks the
    // guest callback's bool result before resuming. A callback can replace
    // the backing store, so retain the first packet address across groups.
    uint64_t advance(cpu::Engine& engine, bool resumed, bool allow_growth = true) {
        if (resumed != (requested != 0) || offset_ >= plan_.size)
            throw std::runtime_error("invalid_agc_context_resume");
        callback = user = requested = 0;
        while (offset_ < plan_.size) {
            const auto need = plan_.groups[group_];
            using Descriptor = std::array<uint64_t, 7>;
            std::array<uint8_t, sizeof(Descriptor)> bytes{};
            if (!dcb || dcb % 8 || dcb > UINT64_MAX - bytes.size() ||
                engine.memory().read(dcb, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_agc_command_buffer");
            const auto [bottom, top, up, cursor_down, grow, data, tail] = std::bit_cast<Descriptor>(bytes);
            if (range_ && bottom >= stack_.bottom && bottom < stack_.top) {
                if (resumed) throw std::runtime_error("invalid_agc_scratch_descriptor");
                cpu::Registers args{};
                args.rdi = dcb;
                args.rsp = rsp_;
                first_ = scoped_append(engine, args, range_->words, stack_, range_->preserved);
                offset_ = plan_.size;
                return first_;
            }
            const auto down = cursor_down ? cursor_down : top;
            if (((bottom | top | up | down) & 3) || bottom > up || up > down || down > top ||
                (!bottom && top))
                throw std::runtime_error("invalid_agc_command_cursors");
            const auto reserved = uint32_t(tail);
            const auto space = (down - up) / 4;
            const auto available = space > reserved ? space - reserved : 0;
            if (available > UINT32_MAX) throw std::runtime_error("unsupported_agc_command_capacity");
            if (available < need) {
                if (resumed) throw std::runtime_error("insufficient_agc_growth");
                if (!allow_growth || !grow || need > UINT32_MAX - reserved)
                    throw std::runtime_error("unsupported_agc_command_capacity");
                callback = grow;
                user = data;
                requested = need + reserved;
                return 0;
            }
            if (range_) return append_range(engine);
            // Context state may be recorded in guest scratch memory for
            // later copying. The submit path independently qualifies its range.
            std::array<uint8_t, 32 * sizeof(uint32_t)> prior{}, bytes_out{};
            const auto words = std::span(plan_.words).subspan(offset_, need);
            const auto packet = agc_queue_detail::append(engine, dcb, words,
                std::span(prior).first(words.size_bytes()), std::span(bytes_out).first(words.size_bytes()),
                agc_queue_detail::Destination::guest_recording);
            if (!first_) first_ = packet;
            offset_ += need;
            ++group_;
            resumed = false;
        }
        return first_;
    }
};

// Cb/src/Registers.cpp and Command/src/Packet.cpp WriteRegisters snapshot
// SH pairs before writing consecutive runs. Bound the entire staged packet
// group by the in-place allocator budget.
inline uint64_t scoped_sh_pairs(cpu::Engine& engine, const cpu::Registers& r) {
    const auto count = uint32_t(r.rdx);
    if (!count) {
        std::array<uint8_t, 8> cursor{};
        if (!r.rdi || r.rdi % 8 || r.rdi > UINT64_MAX - 24 ||
            engine.memory().read(r.rdi + 16, cursor) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_agc_command_buffer");
        return std::bit_cast<uint64_t>(cursor);
    }
    if (count > 0x3fff || !r.rsi || r.rsi > UINT64_MAX - count * 8)
        throw std::runtime_error("invalid_agc_register_list");
    std::vector<uint32_t> pairs(count * 2);
    if (engine.memory().read(r.rsi, {reinterpret_cast<uint8_t*>(pairs.data()), count * 8}) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_agc_register_list");
    std::vector<uint32_t> words;
    for (size_t i = 0; i < count;) {
        const auto first = pairs[i * 2] & 0xffff;
        const auto at = words.size();
        words.push_back(0);
        words.push_back(first);
        do {
            words.push_back(pairs[i * 2 + 1]);
            ++i;
        } while (i < count && (pairs[i * 2] & 0xffff) == first + words.size() - at - 2);
        words[at] = 0xc0007600u | (uint32_t(words.size() - at - 2) << 16);
    }
    return append_agc_packet(engine, r.rdi, words, 0);
}

inline uint64_t scoped_instances(cpu::Engine& engine, const cpu::Registers& r) {
    return append_agc_packet(engine, r.rdi, scoped_record_detail::instances(r));
}
}
