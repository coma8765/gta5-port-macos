#pragma once
#include "runtime/native_startup.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// Other gain callers share this import. Only the profiled nested caller
// may select a voice through its corresponding stack layout.
inline bool matches_nested_gain(const PlatformCall& site, const cpu::Exit& exit, uint64_t ret,
                                cpu::GuestMemory& memory, auto ready) {
    const auto& r = exit.state;
    if (exit.reason != cpu::Reason::service || exit.trap_pc != site.trap_pc ||
        r.rip != site.trap_pc + 1 || ret != site.return_pc || r.rsp != site.rsp ||
        r.rsp > UINT64_MAX - 72 || r.rbp != r.rsp + 56 || !r.rdi ||
        r.rsi != site.output || r.rdx != site.length || !ready(r.rdi)) return false;
    auto saved = [&](uint64_t offset, uint64_t expected) {
        std::array<uint8_t, 8> bytes{};
        return memory.read(r.rsp + offset, bytes) == cpu::CopyResult::ok &&
               std::bit_cast<uint64_t>(bytes) == expected;
    };
    return saved(24, r.rdi) && saved(64, site.source);
}
}
