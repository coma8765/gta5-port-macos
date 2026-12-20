#pragma once

#include "fex_operand.hpp"

namespace ps5::cpu {
// Only forward from the immediately preceding operation. Other GPRs
// used by the address must retain their fragment-entry values.
struct FexAddress {
    static bool can_forward(const FexOperand& prior, unsigned offset,
                            unsigned pc_offset, unsigned dependencies) {
        // Only capture a plain integer load at fragment entry, before any
        // other memory or register effects. Its value can be committed as
        // a one-instruction prefix if a later access needs Unicorn.
        const bool load = !offset && !prior.vex && !prior.extended && prior.opcode == 0x8b;
        return (prior.lea || load) && offset + prior.length == pc_offset &&
               dependencies == (1u << prior.reg);
    }

    // Natural alignment and full-width ordinary read access are checked
    // by the caller. Use an acquire load for x86 load ordering on ARM64.
    static uint64_t capture(const uint8_t* host, bool wide) {
        return wide ? __atomic_load_n(reinterpret_cast<const uint64_t*>(host), __ATOMIC_ACQUIRE)
                    : __atomic_load_n(reinterpret_cast<const uint32_t*>(host), __ATOMIC_ACQUIRE);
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
