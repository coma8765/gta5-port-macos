#pragma once

#include "profile.hpp"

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
        return indirect::address(engine, args, Header);
    } else {
        args.rsi = uint32_t(regs.rsi);
        return indirect::add(engine, args, Header);
    }
}

// AnyPS5 7251c7a8 libSceAgc/Cb/src/Dispatch.cpp and Command/src/Draw.cpp.
inline uint64_t scoped_dispatch_packet(cpu::Engine& engine, const cpu::Registers& r) {
    return append_agc_packet(engine, r.rdi, std::array<uint32_t, 5>{
        0xc0031500, uint32_t(r.rsi), uint32_t(r.rdx), uint32_t(r.rcx), (uint32_t(r.r8) & 0xa038u) | 0x41u});
}

inline uint64_t scoped_draw_auto(cpu::Engine& engine, const cpu::Registers& r) {
    const auto flags = r.rdx & (1ull << 32) ? 0u : (uint32_t(r.rdx) >> 3) & 0x20u;
    return append_agc_packet(engine, r.rdi, std::array<uint32_t, 3>{0xc0012d00, uint32_t(r.rsi), flags | 2});
}

inline uint64_t scoped_reset_queue(cpu::Engine& engine, const cpu::Registers& r) {
    auto args = r;
    args.rsi = uint32_t(r.rsi);
    args.rdx = uint32_t(r.rdx);
    return agc_reset_queue(engine, args);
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

// DcbState/src/ContextState.cpp. Reserve and publish the complete operation
// in one checked append so an exhausted buffer cannot retain a partial group.
inline uint64_t scoped_context_state(cpu::Engine& engine, const cpu::Registers& r) {
    const auto op = uint32_t(r.rsi);
    if (op > 3) throw std::runtime_error("invalid_agc_context_operation");
    if (op == 1) return append_agc_packet(engine, r.rdi,
        std::array<uint32_t, 5>{0xc0012800, 0, 0x80018001, 0xc0001200, 1});
    std::array<uint32_t, 32> words{};
    size_t n = 0;
    auto pad = [&](unsigned count) {
        words[n] = 0xc0001000u | ((count - 2) << 16);
        n += count;
    };
    if (op == 2) pad(3);
    pad(5);
    if (op) {
        pad(8);
        pad(9);
        if (op == 3) pad(3);
        pad(2);
        if (op == 3) pad(5);
    }
    words[0] |= 0x68;
    words[1] = op;
    return append_agc_packet(engine, r.rdi, std::span(words).first(n), 0);
}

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
    return append_agc_packet(engine, r.rdi, std::array<uint32_t, 2>{0xc0002f00, uint32_t(r.rsi)});
}
}
