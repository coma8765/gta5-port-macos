#pragma once
#include "services/compare.hpp"
#include "services/format.hpp"
#include "services/label.hpp"
#include "services/scoped_vsnprintf.hpp"

namespace ps5::services {
// Primary adapter offsets in experiments/live/profile.hpp. Check the NID
// as well as the offset before selecting the direct SysV calling convention.
inline bool batch11_primary(uint64_t offset, std::string_view nid) noexcept {
    return (offset==50 && nid==snprintf_nid) || (offset==78 && nid==sprintf_s_nid) ||
           (offset==126 && nid==qsort_nid);
}

inline bool verified_sort_u32(cpu::GuestMemory& memory, const cpu::Registers& r) {
    if (!r.rdi || r.rdx!=4 || r.rsi<2 || r.rsi>4096 || r.rdi>UINT64_MAX-(4*r.rsi-1))
        return false;
    // Clang x86_64 -O2 -fomit-frame-pointer for unsigned 32-bit keys:
    // mov (%rdi),%eax; cmp (%rsi),%eax; seta %al; sbb $0,%al;
    // movsbl %al,%eax; ret. CF supplies the negative case. Only this exact
    // side-effect-free comparator can be replaced by the existing sort_u32.
    constexpr std::array<uint8_t,13> ascending{
        0x8b,0x07,0x3b,0x06,0x0f,0x97,0xc0,0x1c,0,0x0f,0xbe,0xc0,0xc3};
    std::array<uint8_t,ascending.size()> code{};
    if (!r.rcx || r.rcx>UINT64_MAX-(code.size()-1) ||
        (r.rcx<r.rdi ? r.rdi-r.rcx<code.size() : r.rcx-r.rdi<4*r.rsi) ||
        memory.read(r.rcx,code)!=cpu::CopyResult::ok || code!=ascending)
        return false;
    return true;
}

inline uint64_t batch11_dispatch(std::string_view nid, cpu::GuestMemory& memory,
                                 const cpu::Registers& r) {
    if (nid==snprintf_nid) return scoped_format(memory,r,FormatSource::bounded_direct);
    if (nid==sprintf_s_nid) {
        // AnyPS5 7251c7a8 libc/src/Formatting.cpp FormatTerminated.
        // Stop before invoking a constraint handler or publishing partial text.
        if (r.rdi && r.rsi && r.rsi<=INT64_MAX && r.rdx) {
            try { return scoped_format(memory,r,FormatSource::secure_direct); }
            catch (const GuestFormatConstraint&) {}
        }
        throw std::runtime_error("unsupported_sprintf_s_constraint_handler");
    }
    if (nid!=qsort_nid) throw std::runtime_error("unknown_batch11_primary");
    if (r.rsi<2) return r.rax;
    if (!r.rdi || r.rdx!=4 || r.rsi>4096 || r.rdi>UINT64_MAX-(4*r.rsi-1))
        throw std::runtime_error("invalid_sort_extent");

    if (!verified_sort_u32(memory, r))
        throw std::runtime_error("unsupported_sort_comparator");
    sort_u32(memory,r.rdi,r.rsi);
    return r.rax;
}
}
