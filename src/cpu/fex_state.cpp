#include "fex_state.hpp"

#include <FEXCore/Core/Context.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <bit>
#if __has_include(<unicorn/x86-resident-dispatch.h>)
#include <unicorn/x86-resident-dispatch.h>
#endif
#include <cstring>

namespace ps5::cpu {
bool transfer(uc_engine* uc, FEXCore::Context::Context& ctx, FEXCore::Core::InternalThreadState* thread,
              FexRegs regs, FexExit* out) {
    constexpr int gpr[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                        UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                        UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                        UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
    auto& state = thread->CurrentFrame->State;
#ifdef UC_X86_CHECKED_BANKS
    if ((out ? regs.write : regs.read) == 0xffff && regs.banks) {
        static_assert(sizeof(state.gregs) == 16 * 8);
        static_assert(sizeof(state.xmm.sse.data[0]) == 16 && sizeof(state.avx_high[0]) == 16);
        if (uc_x86_checked_banks(uc, state.gregs, state.xmm.sse.data, state.avx_high,
                                 out ? regs.vwrite : regs.vread, out != nullptr)) {
            if (!out) return true;
            regs.write = regs.vwrite = 0;
        }
    }
#endif
    if (!out && !regs.vread && std::has_single_bit(regs.read)) {
        const auto i = std::countr_zero(regs.read);
        return uc_reg_read(uc, gpr[i], &state.gregs[i]) == UC_ERR_OK;
    }
    // Up to 16 GPRs, 16 YMMs, EFLAGS, MXCSR and RIP.
    int ids[35];
    void* values[35];
    int count = 0;
    for (unsigned bits = !out ? regs.read : regs.write; bits; bits &= bits - 1) {
        const int i = std::countr_zero(bits);
        ids[count] = gpr[i];
        values[count++] = &state.gregs[i];
    }

    // The Darwin NEON backend uses split AVX storage (SupportsAVX,
    // !SupportsSVE256). Marshal just the YMMs touched by this fragment.
    alignas(16) uint64_t ymm[16][4];
    for (unsigned bits = !out ? regs.vread : regs.vwrite; bits; bits &= bits - 1) {
        const int i = std::countr_zero(bits);
        ids[count] = UC_X86_REG_YMM0 + i;
        values[count++] = ymm[i];
        if (out) {
            std::memcpy(ymm[i], state.xmm.sse.data[i], 16);
            std::memcpy(ymm[i] + 2, state.avx_high[i], 16);
        }
    }
    if (!out) {
        if (count && uc_reg_read_batch(uc, ids, values, count) != UC_ERR_OK) return false;
        for (unsigned bits = regs.vread; bits; bits &= bits - 1) {
            const int i = std::countr_zero(bits);
            std::memcpy(state.xmm.sse.data[i], ymm[i], 16);
            std::memcpy(state.avx_high[i], ymm[i] + 2, 16);
        }
        return true;
    }

    uint32_t flags = out->flags;
    if (regs.flags) {
        constexpr uint32_t arithmetic = 0x8d5; // CF PF AF ZF SF OF
        const auto result =
#ifdef PS5_ARM_NATIVE_HEADER
            out->compact ? out->compact_flags :
#endif
            ctx.ReconstructCompactedEFLAGS(thread, false, nullptr, 0);
        flags = (flags & ~arithmetic) | (result & arithmetic);
        // AF is architecturally undefined for logical instructions. Match Unicorn.
        if (regs.logical) flags &= ~0x10u;
        ids[count] = UC_X86_REG_EFLAGS;
        values[count++] = &flags;
    }
    if (out->mxcsr) {
        ids[count] = UC_X86_REG_MXCSR;
        values[count++] = out->mxcsr;
    }
    // A deferred bank spill must preserve the current service/RET continuation.
    if (!out->publish_pc)
        return !count || uc_reg_write_batch(uc, ids, values, count) == UC_ERR_OK;
    // Keep the control transfer last, including when emitting a single update.
    if (!count) return uc_reg_write(uc, UC_X86_REG_RIP, &out->pc) == UC_ERR_OK;
    ids[count] = UC_X86_REG_RIP;
    values[count++] = &out->pc;
    return uc_reg_write_batch(uc, ids, values, count) == UC_ERR_OK;
}
}
