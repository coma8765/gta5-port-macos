#pragma once

#include "scoped_ampr.hpp"

namespace ps5::services {
// ps5rs libSceAmpr. Each measure entry has its own ABI without a buffer.
inline constexpr std::array<std::string_view, 8> ampr_gather_nids{
    "mZSbNJVJpV8", "BVmR1H8l+XI", "Jg-AgkdJHkk", "YPxkUDhgoNI",
    "qesF88X4DRg", "DXmgc5op8Yw", "7nXGDGMXSqo", "rddQYXM0CjM"
};

// AnyPS5 7251c7a8 libSceAmpr/Export.cpp:536-565,826-843 and
// libkernel/Apr/include/AprCommandBuffer.hpp. Recording touches only
// the descriptor and command stream. Neither state pointer is consumed.
inline uint64_t ampr_gather(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
    using namespace ampr_detail;
    const auto& [gather, both, scatter, reset, m_gather, m_both, m_scatter, m_reset] = ampr_gather_nids;
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, busy = 0x80020010, perm = 0x80020001;
    if (nid == m_reset) return 8;
    if (nid == m_gather) return read_size(0, r.rdi, r.rsi) ? 12 : invalid;
    if (nid == m_both || nid == m_scatter)
        return read_size(r.rdi, r.rsi, nid == m_both ? r.rdx : 0) ? 40 : invalid;

    std::array<uint32_t, 10> words{};
    if (nid == gather) {
        if (!read_size(0, r.rcx, r.r8)) return invalid;
        words = {29u | uint32_t(r.r8 >> 32) << 8, uint32_t(r.rcx - 1), uint32_t(r.r8)};
    } else if (nid == scatter || nid == both) {
        const uint64_t offset = nid == both ? r.r9 : 0;
        if (!read_size(r.rcx, r.r8, offset)) return invalid;
        words = std::bit_cast<decltype(words)>(std::array<uint64_t, 5>{
            (40ull << 32) | (nid == both ? 15u : 14u), 0, r.rcx, r.r8, offset});
    } else if (nid == reset) words = {16, 8};
    else throw std::runtime_error("unsupported_ampr_gather");

    if (!r.rdi) return invalid;
    Buffer b{};
    if (!valid(r.rdi, sizeof(b)) || memory.read(r.rdi, bytes(b)) != cpu::CopyResult::ok)
        return fault;
    if (nid != reset && !(b.recording & 1)) return invalid;
    if (!b.base) return perm;
    const uint32_t n = nid == gather ? 12 : words[1];
    if (n > b.size || b.offset > b.size - n) return busy;
    if (b.count >= 0x7fffffffu) return invalid;
    if (b.base > UINT64_MAX - b.offset) return fault;
    const auto dest = b.base + b.offset;
    b.offset += n;
    ++b.count;
    b.recording |= 4;
    if (nid == reset) b.recording &= 0xfffe;
    return publish(memory, {{dest, bytes(words).first(n)}, {r.rdi, bytes(b)}}) ? 0 : fault;
}
}
