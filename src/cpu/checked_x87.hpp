#pragma once
#include "arm_x87.hpp"
#include <unicorn/unicorn.h>

namespace ps5::cpu::arm_native {
// Use the same physical ten-byte registers as the checkpoint adapter.
// The XMM/YMM and MXCSR state is owned by the ordinary vector transfer.
inline bool transfer_x87(X87Bank& bank, bool write) {
    int ids[10]{UC_X86_REG_FPSW, UC_X86_REG_FPTAG};
    void* values[10]{&bank.status, &bank.tags};
    int n = 2;
    for (int i = 0; i < 8; ++i) {
        if (write && !(bank.dirty & (1u << i))) continue;
        ids[n] = UC_X86_REG_FP0 + i;
        values[n++] = &bank.regs[i];
    }
    auto* uc = static_cast<uc_engine*>(bank.context);
    return (write ? uc_reg_write_batch(uc, ids, values, n)
                  : uc_reg_read_batch(uc, ids, values, n)) == UC_ERR_OK;
}
}
