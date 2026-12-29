#pragma once
#include <cstdint>

namespace ps5::cpu::arm_native {
// One native dispatch borrows the checked thread's physical x87 registers.
// A checked instruction (including EMMS) can change any part of this bank.
struct X87Bank {
    struct Register {
        uint64_t significand;
        uint16_t sign_exponent;
        bool operator==(const Register&) const = default;
    };
    void* context;
    bool (*transfer)(X87Bank&, bool);
    Register regs[8];
    uint16_t status, tags;
    bool active = false;
    uint8_t dirty = 0;

    X87Bank(void* c, bool (*f)(X87Bank&, bool)) : context(c), transfer(f) {}

    bool enter(bool require_active = false) {
        if (active) return true;
        if (!transfer(*this, false) || (status & 0x80)) return false;
        // The checked SSSE3 helper does not enter MMX mode itself.
        // Share its result only if TOP and the non-empty tags already agree.
        if (require_active && ((status & 0x3800) || (tags & (tags >> 1) & 0x5555))) return false;
        status &= ~0x3800u;
        tags = 0;
        active = true;
        return true;
    }

    void put(unsigned index, uint64_t bits) {
        // The checked engine aliases the low 64 bits of FPn and retains
        // the other two bytes. TOP never rotates the MMX register number.
        regs[index].significand = bits;
        dirty |= 1u << index;
    }

    bool publish() {
        if (!active) return true;
        if (!transfer(*this, true)) return false;
        active = false;
        dirty = 0;
        return true;
    }
};
}
