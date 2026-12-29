#pragma once
#include "x87_state.hpp"
#include <algorithm>

namespace ps5::cpu::x87 {
namespace transfer {
struct Rounded {
    uint64_t magnitude;
    bool inexact, up;
};

// Round the full x87 significand once, including the exact half at shift 64.
// The status word reports an increment in magnitude for either sign.
inline Rounded round(Value v, unsigned shift, unsigned mode) {
    if (!shift) return {v.significand, false, false};
    const auto kept = shift < 64 ? v.significand >> shift : 0;
    const auto tail = shift < 64 ? v.significand - (kept << shift) : v.significand;
    const auto half = shift <= 64 ? 1ull << (shift - 1) : 0;
    const bool up = mode ? tail && mode == ((v.sign_exponent >> 15) ? 1u : 2u)
                         : half && (tail > half || (tail == half && (kept & 1)));
    return {kept + up, tail != 0, up};
}

// Precision is reported after conversion. Even when unmasked, it does
// not cancel the memory write or the corresponding pop.
inline void inexact(State& s, bool up) {
    if (up) s.sw |= c1;
    s.raise(precision);
}

template<class UInt>
inline bool integer(State& s, Value v, bool truncate, UInt& result) {
    constexpr uint64_t limit = 1ull << (8 * sizeof(UInt) - 1);
    const int exponent = int(v.sign_exponent & 0x7fff) - 16383;
    const bool negative = v.sign_exponent >> 15;
    if (!unsupported(v) && exponent <= 63) {
        const auto r = round(v, 63 - exponent, truncate ? 3 : (s.cw >> 10) & 3);
        if (r.magnitude <= limit - !negative) {
            result = UInt(negative ? 0 - r.magnitude : r.magnitude);
            if (r.inexact) inexact(s, r.up);
            return true;
        }
    }
    result = limit; // Integer indefinite. Invalid takes priority over precision.
    return !s.raise(invalid);
}

template<class UInt>
inline bool floating(State& s, Value v, UInt& result) {
    constexpr int fraction = sizeof(UInt) == 4 ? 23 : 52;
    constexpr int bias = sizeof(UInt) == 4 ? 127 : 1023;
    constexpr UInt inf = UInt(2 * bias + 1) << fraction;
    constexpr UInt sign = UInt{1} << (8 * sizeof(UInt) - 1);
    if (unsupported(v) || is_snan(v)) {
        if (s.raise(invalid)) return false;
        v = unsupported(v) ? indefinite : quiet(v);
    }
    const bool negative = v.sign_exponent >> 15;
    result = negative ? sign : 0;
    if (is_zero(v)) return true;
    if (is_nan(v) || is_inf(v)) {
        result |= inf | UInt(v.significand >> (63 - fraction));
        return true;
    }
    const unsigned mode = (s.cw >> 10) & 3;
    const int exponent = std::max(1, v.sign_exponent & 0x7fff) - 16383 + bias;
    const auto r = round(v, 63 - fraction + std::max(0, 1 - exponent), mode);
    const auto magnitude = (uint64_t(std::max(0, exponent - 1)) << fraction) + r.magnitude;
    if (exponent > 2 * bias || magnitude >= inf) {
        if (s.raise(overflow)) return false;
        const bool outward = !mode || mode == (negative ? 1u : 2u);
        result |= outward ? inf : inf - 1;
        inexact(s, outward);
        return true;
    }
    // Test tininess after rounding at destination precision with an
    // unbounded exponent. An exact tiny store can trap only with UM clear.
    const bool tiny = exponent < 0 || (exponent == 0 &&
        round(v, 63 - fraction, mode).magnitude < (2ull << fraction));
    if (tiny && (r.inexact || !(s.cw & underflow)) && s.raise(underflow)) return false;
    if (r.inexact) inexact(s, r.up);
    result |= UInt(magnitude);
    return true;
}

inline void load_float(State& s, Value v, bool subnormal) {
    if (!s.empty(7)) {
        s.push(indefinite);
        return;
    }
    if (is_snan(v)) {
        if (s.raise(invalid)) return;
        v = quiet(v);
    }
    // FLD normalizes the source and pushes it even if DM is clear.
    s.push(v);
    if (subnormal) s.raise(denormal);
}

inline void fucomi(State& s, unsigned i, bool pop, uint32_t& flags) {
    constexpr uint32_t cf = 1, pf = 4, zf = 64;
    flags &= ~0x890u; // OF, SF and AF clear even for unmasked invalid.
    const auto a = s.st(), b = s.st(i);
    unsigned relation = zf | pf | cf;
    if (s.empty() || s.empty(i)) {
        if (s.stack_fault(false)) return;
    } else if (unsupported(a) || unsupported(b) || is_snan(a) || is_snan(b)) {
        if (s.raise(invalid)) return;
    } else if (!is_nan(a) && !is_nan(b)) {
        if ((is_denormal(a) || is_denormal(b)) && s.raise(denormal)) return;
        const auto cmp = compare(a, b);
        relation = cmp < 0 ? cf : cmp == 0 ? zf : 0;
    }
    flags = (flags & ~(cf | pf | zf)) | relation;
    if (pop) s.pop();
}
} // namespace transfer

// The caller preflights precisely the decoded memory width. A pending
// exception can retire the opcode without producing a memory result.
inline bool stack(State& s, uint8_t opcode, uint8_t modrm, uint8_t* mem, uint32_t& flags, bool& store) {
    const unsigned i = modrm & 7, group = (modrm >> 3) & 7;
    const auto old = s.sw;
    s.sw &= ~c1;
    store = false;
    if (modrm >= 0xc0) {
        if (opcode == 0xd9 && (modrm == 0xe8 || modrm == 0xee)) {
            s.push(modrm == 0xe8 ? one : zero);
        } else if (opcode == 0xd9 && group == 0) {
            // ST(i) refers to the stack before TOP is decremented.
            if (!s.empty(7) || !s.empty(i)) s.push(s.st(i));
            else if (!s.stack_fault(false)) s.push(indefinite);
        } else if (opcode == 0xd9 && group == 1) {
            const bool empty0 = s.empty(), emptyi = s.empty(i);
            if ((empty0 || emptyi) && s.stack_fault(false)) return true;
            const auto a = empty0 ? indefinite : s.st();
            s.set(0, emptyi ? indefinite : s.st(i));
            s.set(i, a);
        } else if (opcode == 0xdd && group == 3) {
            if (s.empty() && s.stack_fault(false)) return true;
            s.set(i, s.empty() ? indefinite : s.st());
            s.pop();
        } else if ((opcode == 0xdb || opcode == 0xdf) && group == 5) {
            transfer::fucomi(s, i, opcode == 0xdf, flags);
        } else if ((opcode == 0xda && group <= 3) || (opcode == 0xdb && group <= 2)) {
            constexpr uint32_t masks[]{1, 64, 65, 4}; // B, E, BE, U
            if (s.empty() || s.empty(i)) {
                if (!s.stack_fault(false)) s.set(0, indefinite);
            } else if (bool(flags & masks[group]) == (opcode == 0xda)) s.set(0, s.st(i));
        } else {
            s.sw = old;
            return false;
        }
        return true;
    }

    switch ((opcode << 4) | group) {
    case 0xd90: {
        const auto raw = read_field<uint32_t>(mem);
        transfer::load_float(s, from_f32(raw), (raw << 1) && (raw << 1) < (1u << 24));
        return true;
    }
    case 0xdd0: {
        const auto raw = read_field<uint64_t>(mem);
        transfer::load_float(s, from_f64(raw), (raw << 1) && (raw << 1) < (1ull << 53));
        return true;
    }
    case 0xdb5: s.push(load80(mem)); return true;
    case 0xdf0: s.push(from_int(read_field<int16_t>(mem))); return true;
    case 0xdb0: s.push(from_int(read_field<int32_t>(mem))); return true;
    case 0xdf5: s.push(from_int(read_field<int64_t>(mem))); return true;
    case 0xd92: case 0xd93: case 0xdd2: case 0xdd3: // FST, FSTP
    case 0xdb7: // FSTP m80
    case 0xdb1: case 0xdd1: case 0xdf7: // FISTTP, FISTP
        break;
    default:
        s.sw = old;
        return false;
    }
    if (s.empty() && s.stack_fault(false)) return true;
    const auto v = s.empty() ? indefinite : s.st();
    if (opcode == 0xdb && group == 7) store80(mem, v);
    else {
        auto write = [&]<class UInt>() {
            UInt bits{};
            if (group == 1 || group == 7) {
                if (!transfer::integer(s, v, group == 1, bits)) return false;
            } else if (!transfer::floating(s, v, bits)) return false;
            std::memcpy(mem, &bits, sizeof(bits));
            return true;
        };
        const bool narrow = opcode == 0xd9 || opcode == 0xdb;
        if (!(narrow ? write.template operator()<uint32_t>() : write.template operator()<uint64_t>())) return true;
    }
    store = true;
    if (group != 2) s.pop();
    return true;
}
}
