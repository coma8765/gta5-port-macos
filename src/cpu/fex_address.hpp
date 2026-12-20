#pragma once

#include "fex_operand.hpp"

namespace ps5::cpu {
// Only forward from the immediately preceding operation. Other GPRs
// used by the address must retain their fragment-entry values.
struct FexAddress {
    static bool can_forward(const FexOperand& prior, unsigned offset,
                            unsigned pc_offset, unsigned dependencies) {
        return prior.lea && offset + prior.length == pc_offset &&
               dependencies == (1u << prior.reg);
    }

    static uint64_t forwarded(const FexOperand& op, const FexOperand& prior, uint64_t value,
                              const uint64_t* gpr) {
        // A dependent address necessarily has a base or index, never RIP.
        if (!prior.wide) value = static_cast<uint32_t>(value);
        auto read = [&](unsigned reg) { return prior.reg == reg ? value : gpr[reg]; };
        uint64_t address = static_cast<uint64_t>(op.displacement);
        if (op.base != FexOperand::none) address += read(op.base);
        if (op.index != FexOperand::none) address += read(op.index) << op.shift;
        return address;
    }
};
}
