#pragma once
#include "x87_state.hpp"

namespace ps5::cpu::x87 {

inline void load_control(State& s, uint16_t cw) {
    s.cw = (cw & 0x1f3f) | 0x40;
    // Changing the masks can expose an earlier exception. ES and B follow
    // the unmasked flags, with delivery deferred to a waiting instruction.
    s.sw = (s.sw & 0x7f7f) | (s.pending() ? 0x8080 : 0);
}

// The 28-byte protected-mode environment uses the same 32-bit pointers
// as FXSAVE without REX.W. Only the latter contains the register payload.
inline void restore_environment(State& s, const uint8_t* p, bool fx) {
    s.sw = read_field<uint16_t>(p + (fx ? 2 : 4));
    load_control(s, read_field<uint16_t>(p));
    s.fop = read_field<uint16_t>(p + (fx ? 6 : 18)) & 0x7ff;
    const auto* pointers = p + (fx ? 8 : 12);
    s.ip = read_field<uint32_t>(pointers);
    s.cs = read_field<uint16_t>(pointers + 4);
    s.dp = read_field<uint32_t>(pointers + 8);
    s.ds = read_field<uint16_t>(pointers + 12);

    // Reclassify each nonempty value for both formats. Only FXSAVE uses
    // abridged physical tags and carries the register data in TOP order.
    const unsigned tags = fx ? p[4] : read_field<uint16_t>(p + 8);
    s.tags = 0xffff;
    for (unsigned i = 0; i < 8; ++i) {
        if (fx) s.st(i) = load80(p + 32 + 16*i);
        const auto n = s.index(i);
        const bool live = fx ? (tags >> n) & 1 : ((tags >> (2*n)) & 3) != 3;
        if (live) s.set(i, s.st(i));
    }
}

// The caller checks pending exceptions for waiting instructions and grants
// the complete memory operand before committing any staged state or bytes.
inline bool environment(State& s, uint8_t opcode, uint8_t modrm, uint8_t* mem,
                        uint32_t& mxcsr, uint8_t* xmm, uint64_t& rax, bool& store) {
    store = false;
    if (opcode == 0x9b) return !s.pending(); // WAIT
    if (opcode == 0x77) { // EMMS preserves TOP and the underlying data.
        s.tags = 0xffff;
        return true;
    }
    if (opcode == 0xdb && modrm == 0xe2) { // FNCLEX
        s.sw &= 0x7f00;
        return true;
    }
    if (opcode == 0xdf && modrm == 0xe0) { // FNSTSW AX
        rax = (rax & ~0xffffULL) | s.sw;
        return true;
    }
    if (modrm >= 0xc0) return false;
    const unsigned group = (modrm >> 3) & 7;
    if (opcode == 0xae) {
        constexpr uint32_t mxcsr_mask = 0xffff; // Includes guest DAZ and FTZ.
        switch (group) {
        case 0: { // FXSAVE. Bytes 416..511 remain untouched.
            write_field(mem, s.cw);
            write_field(mem + 2, s.sw);
            uint16_t occupied = 0;
            for (unsigned i = 0; i < 8; ++i) {
                if (!s.empty(i)) occupied |= 1u << s.index(i);
                store80(mem + 32 + 16*i, s.st(i));
                std::memset(mem + 42 + 16*i, 0, 6);
            }
            write_field(mem + 4, occupied);
            write_field(mem + 6, uint16_t(s.fop & 0x7ff));
            write_field(mem + 8, uint32_t(s.ip));
            write_field(mem + 12, uint32_t(s.cs));
            write_field(mem + 16, uint32_t(s.dp));
            write_field(mem + 20, uint32_t(s.ds));
            write_field(mem + 24, mxcsr);
            write_field(mem + 28, mxcsr_mask);
            std::memcpy(mem + 160, xmm, 16*16);
            store = true;
            return true;
        }
        case 1: // FXRSTOR ignores the saved MXCSR_MASK.
        case 2: { // [V]LDMXCSR
            const auto value = read_field<uint32_t>(mem + (group == 1 ? 24 : 0));
            if (value & ~mxcsr_mask) return false;
            if (group == 1) {
                restore_environment(s, mem, true);
                std::memcpy(xmm, mem + 160, 16*16);
            }
            mxcsr = value;
            return true;
        }
        case 3: // [V]STMXCSR
            write_field(mem, mxcsr);
            store = true;
            return true;
        default: return false;
        }
    }
    if (opcode == 0xdd && group == 7) { // FNSTSW m16
        write_field(mem, s.sw);
        store = true;
        return true;
    }
    if (opcode != 0xd9) return false;
    switch (group) {
    case 4: // FLDENV
        restore_environment(s, mem, false);
        return true;
    case 5: // FLDCW
        load_control(s, read_field<uint16_t>(mem));
        return true;
    case 6: // FNSTENV captures the original state before masking exceptions.
        write_field(mem, uint32_t(s.cw));
        write_field(mem + 4, uint32_t(s.sw));
        write_field(mem + 8, uint32_t(s.tags));
        write_field(mem + 12, uint32_t(s.ip));
        write_field(mem + 16, s.cs);
        write_field(mem + 18, uint16_t(s.fop & 0x7ff));
        write_field(mem + 20, uint32_t(s.dp));
        write_field(mem + 24, uint32_t(s.ds));
        load_control(s, s.cw | 63);
        store = true;
        return true;
    case 7: // FNSTCW
        write_field(mem, s.cw);
        store = true;
        return true;
    default: return false;
    }
}
}
