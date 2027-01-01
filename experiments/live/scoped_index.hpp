#pragma once

#include "scoped_append.hpp"
#include "scoped_dma.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
inline constexpr std::array<std::string_view, 11> scoped_index_nids{
    "CtB+A9-VxO0", // DcbDispatchIndirect
    "j3EtxFkSIhQ", // AcbDispatchIndirect
    "t1vNu082-jM", // DcbDrawIndexIndirect
    "8N2tmT3jmC8", // DcbSetIndexCount
    "l4fM9K-Lyks", // DcbSetIndexBuffer
    "B+aG9DUnTKA", // DcbDrawIndexOffset
    "1q1titRBL6o", // DcbDrawIndirect
    "q88lQ+GP5Yk", // DcbDrawIndex
    "ypVBz4uPKcQ", // DcbDrawIndexIndirectMulti
    "Rlx+bykm0r0", // DcbDrawIndexMultiInstanced
    "kUlvghKs-mA", // DcbDrawIndirectMulti
};

namespace scoped_detail {
// AnyPS5 7251c7a8 libSceAgc/Command/src/Draw.cpp. Modifier bit 32
// suppresses the initiator flag even when the low dword requests it.
inline uint32_t draw_initiator(uint64_t modifier, bool indexed) {
    const auto flag = modifier & (1ull << 32) ? 0u : ((uint32_t(modifier) >> 3) & 0x20u);
    return flag | (indexed ? 0u : 2u);
}

inline auto draw_index_offset_words(const cpu::Registers& regs) {
    const auto count = uint32_t(regs.rdx);
    return std::array<uint32_t, 5>{0xc0033500, count ? count : 1u, uint32_t(regs.rsi), count,
                                   draw_initiator(regs.rcx, true)};
}

inline uint32_t draw_location(uint32_t modifier, uint32_t enable, unsigned shift) {
    if (!(modifier & enable)) return 0x280;
    const auto stage = modifier >> 29;
    const auto base = stage == 3 || stage == 5 ? 0x10cu : 0x8cu;
    return base + ((modifier >> shift) & 31u);
}
}

inline constexpr auto scoped_draw_index_offset_nid = scoped_index_nids[5];

// AnyPS5 7251c7a8 libSceAgc/{Acb,DcbFlow}/src/Dispatch.cpp and
// DcbDraw/src/{DrawIndexed,DrawNonIndexed,IndexBuffer}.cpp. Argument and
// index addresses are recorded as operands, never read as part of recording.
inline uint64_t scoped_index(cpu::Engine& engine, std::string_view nid, const cpu::Registers& r,
                             ScopedStackBounds stack) {
    using scoped_detail::draw_initiator;
    using scoped_detail::draw_location;
    const auto& ids = scoped_index_nids;
    auto emit = [&](std::initializer_list<uint32_t> words) {
        return scoped_append(engine, r, words, stack);
    };
    auto hi = [](uint64_t v) { return uint32_t(v >> 32); };
    const auto a = uint32_t(r.rsi), b = uint32_t(r.rdx);
    if (nid == ids[0]) return emit({0xc0011600, a, (b & 0xa038u) | 0x41u});
    if (nid == ids[1]) return emit({0xc0021600, a, hi(r.rsi), (b & 0xa038u) | 0x41u});
    if (nid == ids[3]) return emit({0xc0001300, a});
    if (nid == ids[4]) return emit({0xc0012600, a & ~1u, hi(r.rsi)});
    if (nid == scoped_draw_index_offset_nid)
        return scoped_append(engine, r, scoped_detail::draw_index_offset_words(r), stack);
    if (nid == ids[7]) {
        if (!r.rdx) throw std::runtime_error("invalid_scoped_index_address");
        return emit({0xc0042700, a, b, hi(r.rdx), a, draw_initiator(r.rcx, true)});
    }
    if (nid == ids[9]) {
        const auto count = uint32_t(r.r8);
        return emit({0xc0017904, 0x342, 0xc6000006,
                     0xc0073a00, a, b, hi(r.rdx), count ? count : 1u, uint32_t(r.rcx), hi(r.rcx),
                     count, 0x80u | draw_initiator(r.r9, true), 0xc0017904, 0x342, 0xc6000000});
    }

    const bool multi = nid == ids[8] || nid == ids[10];
    const bool indexed = nid == ids[2] || nid == ids[8];
    if (!multi && !indexed && nid != ids[6]) throw std::runtime_error("unsupported_scoped_index");
    auto modifier = r.rdx;
    if (multi) {
        if (b == 1 && (!r.r8 || r.r8 % 4)) throw std::runtime_error("invalid_scoped_count_address");
        check_scoped_stack(r.rsp, 16, stack);
        modifier = scoped_detail::dcb_stack<uint64_t>(engine, r.rsp, 8);
    }
    const auto low = uint32_t(modifier);
    const auto vertex = draw_location(low, 1, 9), instance = draw_location(low, 4, 19);
    const auto initiator = draw_initiator(modifier, indexed);
    if (!multi)
        return emit({indexed ? 0xc0032500u : 0xc0032400u, a, vertex, instance, initiator});

    const auto control = draw_location(low, 8, 24) | ((low & 16u) << 23) |
                         ((b & 1u) << 30) | ((low & 8u) << 28);
    return emit({0xc0017904, 0x342, indexed ? 0xc6000005u : 0xc6000008u,
                 indexed ? 0xc0083800u : 0xc0082c00u, a, vertex, instance, control,
                 uint32_t(r.rcx), uint32_t(r.r8), hi(r.r8), uint32_t(r.r9), initiator,
                 0xc0017904, 0x342, 0xc6000000});
}
}
