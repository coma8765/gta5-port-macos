#pragma once
#include "ps5/cpu.hpp"

namespace ps5::cpu::arm_native {

// Diagnostic copy only. The resident context and its pending FEX writes
// remain authoritative, including at service boundaries.
struct WorkerBank {
    uint64_t gpr[16]{};
    alignas(16) uint64_t ymm[16][4]{};
    uint64_t rip{}, fs{};
    uint32_t flags{}, mxcsr{};
    uint16_t fpcw{};
    bool operator==(const WorkerBank&) const = default;

    bool matches(const Registers& r) const {
        return rip == r.rip && fs == r.fs && gpr[0] == r.rax && gpr[1] == r.rcx &&
               gpr[2] == r.rdx && gpr[4] == r.rsp && gpr[5] == r.rbp && gpr[6] == r.rsi &&
               gpr[7] == r.rdi && gpr[8] == r.r8 && gpr[9] == r.r9 && gpr[11] == r.r11;
    }
};

struct WorkerShadowStats {
    uint64_t snapshots{}, resumes{}, restores{}, pending{}, unavailable{}, mismatches{};
};
WorkerShadowStats worker_shadow_stats(Engine&);
}
