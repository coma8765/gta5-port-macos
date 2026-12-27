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
    uint64_t pending_checks{}, clean_vectors{}, rsp_mismatches{}, vector_mismatches{};

    // The next lazy dispatch reuses RSP and all live vector slots. Dirty
    // values belong to FEX alone. Unloaded slots contain arbitrary bits.
    void check_pending(const WorkerBank& checked, uint64_t rsp, uint16_t live, uint16_t dirty,
                       const uint64_t (&low)[16][2], const uint64_t (&high)[16][2]) {
        ++pending_checks;
        const bool wrong_stack = checked.gpr[4] != rsp;
        rsp_mismatches += wrong_stack;
        const auto before = vector_mismatches;
        for (unsigned i = 0; i < 16; ++i) {
            if (!(live & ~dirty & (1u << i))) continue;
            ++clean_vectors;
            const auto& v = checked.ymm[i];
            vector_mismatches += v[0] != low[i][0] || v[1] != low[i][1] ||
                                 v[2] != high[i][0] || v[3] != high[i][1];
        }
        mismatches += wrong_stack || before != vector_mismatches;
    }
};
WorkerShadowStats worker_shadow_stats(Engine&);
}
