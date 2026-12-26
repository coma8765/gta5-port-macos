#pragma once

#include "scoped_append.hpp"
#include "runtime/agc_indirect.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <string_view>
#include <vector>

namespace ps5::runtime::live_profile {
// libSceAgc, CSV ranks 21, 27, 45, 46, 60, 64, 65, 68, 70.
// The first entry is also the primary sh_direct_nid (user_trap + 180).
inline constexpr std::array<std::string_view, 9> scoped_register_nids{
    "n2fD4A+pb+g", "pFLArOT53+w", "MDLD5Ly94Xk", "03RZmELWWzw", "LHFXRrlTPD8",
    "w4-d0n60hdo", "whb1RL7K4Ss", "nCUgItdN2ms", "fRG-JOH5+sI"};

namespace scoped_detail {
inline uint64_t register_cursor(cpu::Engine& engine, uint64_t buffer) {
    std::array<uint8_t, 8> bytes{};
    if (!buffer || buffer % 8 || buffer > UINT64_MAX - 24 ||
        engine.memory().read(buffer + 16, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_command_buffer");
    return std::bit_cast<uint64_t>(bytes);
}

// AnyPS5 7251c7a8 Cb/src/Registers.cpp and Command/src/Packet.cpp.
// Snapshot explicit values before Reserve can call guest code. A null
// source reserves the payload in the eventual destination, not the old one.
struct RegisterRange {
    std::vector<uint32_t> words;
    uint32_t preserved{};
    uint32_t size() const { return uint32_t(words.size()) + preserved; }
};

inline RegisterRange prepare_range(cpu::Engine& engine, const cpu::Registers& r, uint32_t header) {
    if (header != 0xc0007600u && header != 0xc0007900u)
        throw std::runtime_error("invalid_agc_register_range");
    const auto count = uint32_t(r.rcx), offset = uint32_t(r.rsi);
    if (count && (count > 0x3fff || offset > 0xffff || count > 0x10000 - offset))
        throw std::runtime_error("invalid_agc_register_range");
    RegisterRange range{{header | (count << 16), offset & 0xffffu}};
    if (!count) return range;
    if (!r.rdx) {
        range.preserved = count;
        return range;
    }
    range.words.resize(count + 2);
    if (r.rdx > UINT64_MAX - count * 4 ||
        engine.memory().read(r.rdx, {reinterpret_cast<uint8_t*>(range.words.data() + 2), count * 4})
            != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_agc_register_range");
    return range;
}

inline uint64_t register_range(cpu::Engine& engine, const cpu::Registers& r,
                               ScopedStackBounds stack, uint32_t header) {
    const auto range = prepare_range(engine, r, header);
    return scoped_append(engine, r, range.words, stack, range.preserved);
}

// WriteRegisters(..., snapshotAll=false) consumes UC pairs one run at a
// time. Reflect earlier output in later aliased source bytes without
// publishing anything until the entire group fits.
inline uint64_t uc_pairs(cpu::Engine& engine, const cpu::Registers& r, ScopedStackBounds stack) {
    const auto count = uint32_t(r.rdx);
    const auto up = register_cursor(engine, r.rdi);
    if (!count) return up;
    if (count > 0x3fff || !r.rsi || r.rsi > UINT64_MAX - count * 8)
        throw std::runtime_error("invalid_agc_register_list");
    std::vector<uint32_t> pairs(count * 2);
    auto* raw = reinterpret_cast<uint8_t*>(pairs.data());
    if (engine.memory().read(r.rsi, {raw, count * 8}) != cpu::CopyResult::ok)
        throw std::runtime_error("unreadable_agc_register_list");
    auto overlay = [&](uint64_t address, const void* data, size_t size) {
        const auto begin = std::max(address, r.rsi);
        const auto end = std::min(address + size, r.rsi + count * 8);
        if (begin < end)
            std::memcpy(raw + (begin - r.rsi), static_cast<const uint8_t*>(data) + (begin - address), end - begin);
    };
    std::vector<uint32_t> words;
    for (size_t i = 0; i < count;) {
        const auto offset = pairs[2*i] & 0xffffu;
        const auto start = words.size();
        words.push_back(0);
        words.push_back(offset);
        do {
            words.push_back(pairs[2*i + 1]);
            ++i;
        } while (i < count && (pairs[2*i] & 0xffffu) == offset + words.size() - start - 2);
        if (words.size() > 0x4001) throw std::runtime_error("unsupported_agc_packet_size");
        words[start] = 0xc0007900u | (uint32_t(words.size() - start - 2) << 16);
        if (up > UINT64_MAX - words.size() * 4)
            throw std::runtime_error("invalid_agc_command_cursors");
        const uint64_t next = up + words.size() * 4;
        overlay(up + start * 4, words.data() + start, (words.size() - start) * 4);
        overlay(r.rdi + 16, &next, sizeof(next));
    }
    return scoped_append(engine, r, words, stack);
}
}

inline uint64_t scoped_registers(cpu::Engine& engine, std::string_view nid,
                                 const cpu::Registers& r, ScopedStackBounds stack) {
    const auto& ids = scoped_register_nids;
    if (nid == ids[0] || nid == ids[2])
        return scoped_detail::register_range(engine, r, stack, nid == ids[0] ? 0xc0007600u : 0xc0007900u);
    if (nid == ids[3]) return scoped_detail::uc_pairs(engine, r, stack);

    // DcbState/src/Registers.cpp passes ShaderRegister by value in RSI.
    if (nid == ids[1] || nid == ids[4] || nid == ids[5]) {
        const auto header = nid == ids[1] ? 0xc0017600u : nid == ids[4] ? 0xc0016900u : 0xc0017900u;
        return scoped_append(engine, r, std::array{header, uint32_t(r.rsi) & 0xffffu, uint32_t(r.rsi >> 32)}, stack);
    }
    // Patch/src/IndirectRegisters.cpp SetIndirectCount replaces the count.
    if (nid == ids[6] || nid == ids[7] || nid == ids[8]) {
        const auto header = nid == ids[6] ? indirect::cx : nid == ids[7] ? indirect::sh : indirect::uc;
        indirect::checked_packet(engine, r.rdi, header);
        const auto count = uint32_t(r.rsi);
        if (count > 0x3fff) throw std::runtime_error("unsupported_agc_indirect_count");
        const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(count);
        if (engine.memory().write(r.rdi + 16, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_packet_unwritable");
        return 0;
    }
    throw std::runtime_error("unsupported_scoped_register_nid");
}
}
