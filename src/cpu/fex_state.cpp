#include "fex_state.hpp"

#include <FEXCore/Core/Context.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <bit>
#include <cstring>

namespace ps5::cpu {
bool transfer(uc_engine* uc, FEXCore::Context::Context& ctx, FEXCore::Core::InternalThreadState* thread,
              FexRegs regs, bool to_fex) {
    constexpr int gpr[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                        UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                        UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                        UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
    auto& state = thread->CurrentFrame->State;
    int ids[33];
    void* values[33];
    int count = 0;
    for (unsigned bits = to_fex ? regs.read : regs.write; bits; bits &= bits - 1) {
        const int i = std::countr_zero(bits);
        ids[count] = gpr[i];
        values[count++] = &state.gregs[i];
    }

    // The Darwin NEON backend uses split AVX storage (SupportsAVX,
    // !SupportsSVE256). Marshal just the YMMs touched by this fragment.
    alignas(16) uint64_t ymm[16][4];
    for (unsigned bits = to_fex ? regs.vread : regs.vwrite; bits; bits &= bits - 1) {
        const int i = std::countr_zero(bits);
        ids[count] = UC_X86_REG_YMM0 + i;
        values[count++] = ymm[i];
        if (!to_fex) {
            std::memcpy(ymm[i], state.xmm.sse.data[i], 16);
            std::memcpy(ymm[i] + 2, state.avx_high[i], 16);
        }
    }
    if (to_fex) {
        if (count && uc_reg_read_batch(uc, ids, values, count) != UC_ERR_OK) return false;
        for (unsigned bits = regs.vread; bits; bits &= bits - 1) {
            const int i = std::countr_zero(bits);
            std::memcpy(state.xmm.sse.data[i], ymm[i], 16);
            std::memcpy(state.avx_high[i], ymm[i] + 2, 16);
        }
        return true;
    }

    uint32_t flags{};
    if (regs.flags) {
        constexpr uint32_t arithmetic = 0x8d5; // CF PF AF ZF SF OF
        if (uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags) != UC_ERR_OK) return false;
        const auto result = ctx.ReconstructCompactedEFLAGS(thread, false, nullptr, 0);
        flags = (flags & ~arithmetic) | (result & arithmetic);
        // AF is architecturally undefined for logical instructions. Match Unicorn.
        if (regs.logical) flags &= ~0x10u;
        ids[count] = UC_X86_REG_EFLAGS;
        values[count++] = &flags;
    }
    return !count || uc_reg_write_batch(uc, ids, values, count) == UC_ERR_OK;
}
}
