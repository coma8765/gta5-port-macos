#pragma once
#include "x87.hpp"

namespace ps5::cpu::arm_native {
// A dispatch borrows the checked thread's physical registers lazily.
// Publish at each exit and invalidate before any checked instruction can
// change them. Ordinary integer and vector blocks pay no register transfers.
struct X87Bank : x87::State {
    using Register = x87::Value;
    void* context;
    bool (*transfer)(X87Bank&, bool);
    bool active{}, dirty{};

    X87Bank(void* c, bool (*f)(X87Bank&, bool)) : context(c), transfer(f) {}
    bool acquire() {
        if (!active) active = transfer(*this, false);
        return active;
    }
    bool enter(bool require_active = false) {
        if (!acquire() || (sw & 0x80)) return false;
        // The checked SSSE3 helper does not enter MMX mode itself.
        if (require_active && (top() || (tags & (tags >> 1) & 0x5555))) return false;
        sw &= ~0x3800u;
        tags = 0;
        dirty = true;
        return true;
    }
    void put(unsigned index, uint64_t bits) {
        // The checked MMX engine retains the upper two bytes of physical FPn.
        regs[index].significand = bits;
        dirty = true;
    }
    bool publish() {
        if (dirty && !transfer(*this, true)) return false;
        dirty = active = false;
        return true;
    }
};
}

namespace ps5::cpu::x87 {
template<uint8_t Op, uint8_t ModRM>
inline bool native(auto& m, uint64_t pc, uint64_t address, uint64_t& rax, uint32_t& flags) {
    constexpr auto form = describe(Op, ModRM);
    static_assert(form.kind != Kind::other);
    // A zero MXCSR is also the dispatcher's "FP unavailable" sentinel.
    if constexpr (form.uses_mxcsr()) if (!m.mxcsr) return false;
    if constexpr (form.kind != Kind::mxcsr) {
        if (!m.x87 || !m.x87->acquire()) return false;
        if (form.waiting && m.x87->pending()) return false;
    }
    if constexpr (form.fx()) if (address & 15) return false;
    uint8_t* mem = nullptr;
    if constexpr (form.bytes) {
        mem = m.template ram<form.write>(address, form.bytes);
        if (!mem) return false;
    }
    // Store helpers write only after all exception and range checks.
    bool store{};
    if constexpr (form.kind == Kind::mxcsr) {
        State unused;
        return environment(unused, Op, ModRM, mem, m.mxcsr, m.xmm, rax, store);
    } else {
        auto& bank = *m.x87;
        if (!apply(form, Op, ModRM, bank, mem, pc, address, m.mxcsr, m.xmm, rax, flags, store))
            return false;
        if constexpr (form.restore()) m.modified = 0xffff;
        if constexpr (form.changes_state(Op, ModRM)) bank.dirty = true;
        return true;
    }
}
}
