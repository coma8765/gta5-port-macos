#pragma once
#include "arm_x87.hpp"
#include <unicorn/unicorn.h>

namespace ps5::cpu::arm_native {
// FPn is physical. Each public Unicorn transfer reads or writes exactly
// ten little-endian bytes, matching the checkpoint representation.
inline bool transfer_x87(X87Bank& s, bool write) {
    static_assert(offsetof(x87::Value, sign_exponent) == 8);
    int ids[16]{UC_X86_REG_FPCW, UC_X86_REG_FPSW, UC_X86_REG_FPTAG, UC_X86_REG_FOP,
                UC_X86_REG_FIP, UC_X86_REG_FDP, UC_X86_REG_FCS, UC_X86_REG_FDS};
    void* values[16]{&s.cw, &s.sw, &s.tags, &s.fop, &s.ip, &s.dp, &s.cs, &s.ds};
    for (int i = 0; i < 8; ++i) {
        ids[8 + i] = UC_X86_REG_FP0 + i;
        values[8 + i] = &s.regs[i];
    }
    auto* uc = static_cast<uc_engine*>(s.context);
    return (write ? uc_reg_write_batch(uc, ids, values, 16)
                  : uc_reg_read_batch(uc, ids, values, 16)) == UC_ERR_OK;
}
}
