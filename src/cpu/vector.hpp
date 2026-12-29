#pragma once
#include "ps5/cpu.hpp"
#include "arm_string.hpp"
#include "vector_neon.hpp"
#include "vector_crypto.hpp"
#include <unicorn/unicorn.h>
#if __has_include(<unicorn/x86-resident-dispatch.h>)
#include <unicorn/x86-resident-dispatch.h>
#endif
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <bit>
#include <cfenv>
#include <cmath>
#include <limits>
#include <type_traits>

namespace ps5::cpu {
#ifdef PS5_CPU_CLASSIC_MXCSR
inline constexpr bool reuse_mxcsr = false;
#else
inline constexpr bool reuse_mxcsr = true;
#endif


#ifdef UC_X86_SCALAR_REGS
inline bool direct_scalar_regs() {
    static const bool enabled = [] {
        const char* value = std::getenv("PS5_CPU_DIRECT_SCALAR_REGS");
        return value && value[0] == '1' && !value[1];
    }();
    return enabled;
}
#endif

inline bool try_read_scalar_regs(bool accelerated, uc_engine* uc, uint32_t& mxcsr,
                                 int i, void* a, int j, void* b, int k = 0, void* c = nullptr) {
#ifdef UC_X86_SCALAR_REGS
    return accelerated && direct_scalar_regs() &&
           uc_x86_read_scalar_regs(uc, &mxcsr, i, a, j, b, k, c);
#else
    return false;
#endif
}

// Checked VEX subset. A null detail with no result delegates unrelated
// instructions to Unicorn. Never use privileged writes for guest operands.
struct VectorStep {
    uint64_t next{};
    std::optional<uint64_t> fault;
    const char* detail = "invalid_instruction";
};

// VRCPPS permits a bounded approximation. Use a rounded integer quotient
// independent of host FP state. Its DAZ/FTZ behavior is unconditional.
inline uint32_t reciprocal_estimate_bits(uint32_t bits) {
    constexpr uint32_t hidden = 1u << 23, infinity = 0x7f800000u;
    const auto sign = bits & 0x80000000u;
    const auto fraction = bits & (hidden - 1);
    const int exponent = (bits >> 23) & 255;
    if (!exponent) return sign | infinity;
    if (exponent == 255) return fraction ? bits | 0x00400000u : sign;
    const int result_exponent = (fraction ? 253 : 254) - exponent;
    if (result_exponent <= 0) return sign;
    const auto result = sign | (uint32_t(result_exponent) << 23);
    if (!fraction) return result;
    const auto divisor = hidden | fraction;
    const auto significand = ((uint64_t{1} << 47) + divisor / 2) / divisor;
    return result | (uint32_t(significand) & (hidden - 1));
}

// VRSQRTPS has no SIMD floating-point exceptions. Use an integer estimate
// independent of host rounding mode and preserve the guest MXCSR unchanged.
inline uint32_t reciprocal_sqrt_estimate_bits(uint32_t bits) {
    constexpr uint32_t sign = 0x80000000u, infinity = 0x7f800000u, hidden = 1u << 23;
    const auto magnitude = bits & ~sign;
    if (magnitude < hidden) return (bits & sign) | infinity; // including signed subnormals
    if (magnitude > infinity) return bits | 0x00400000u;
    if (bits & sign) return 0xffc00000u;
    if (magnitude == infinity) return 0;

    // x = m * 2^(2k + odd), 1 <= m < 2. Compute 2/sqrt(m * 2^odd)
    // in Q19 by taking the integer square root of its scaled square. The
    // relative error is below 2^-19, inside the ISA limit of 1.5 * 2^-12.
    const int exponent = int(bits >> 23) - 127;
    const int odd = exponent & 1;
    const auto significand = hidden | (bits & (hidden - 1));
    const uint64_t square = (uint64_t{1} << (63 - odd)) / significand;
    uint32_t root = 0;
    for (uint32_t bit = 1u << 20; bit; bit >>= 1) {
        const auto trial = root | bit;
        if (uint64_t(trial) * trial <= square) root = trial;
    }
    // The exact result 2.0 carries into the biased exponent.
    return (uint32_t(125 - ((exponent - odd) / 2)) << 23) + (root << 4);
}

// Scoped binary32/binary64 arithmetic uses the existing nearest-even gradual-underflow
// operation between DAZ input conversion and FTZ output conversion. Track
// fresh flags separately so a sticky underflow cannot flush a later result.
inline bool prepare_scoped_fp(bool scoped, uint32_t& status, auto&... inputs) {
    if (!scoped || !(status & 0x8040u)) return false;
    if (status & 0x40u) {
        auto daz = []<class Word>(Word& value) {
            constexpr Word sign = Word{1} << (8 * sizeof(Word) - 1);
            constexpr Word normal = Word{1} << (sizeof(Word) == 8 ? 52 : 23);
            if ((value & ~sign) < normal) value &= sign;
        };
        (daz(inputs), ...);
    }
    status &= ~0x807fu; // Keep rounding and exception masks for validation.
    return true;
}

template<class Word>
inline void finish_scoped_fp(Word& value, uint32_t& status, uint32_t original) {
    constexpr Word sign = Word{1} << (8 * sizeof(Word) - 1);
    constexpr Word normal = Word{1} << (sizeof(Word) == 8 ? 52 : 23);
    const auto magnitude = value & ~sign;
    // FTZ also flushes exact subnormals and tiny inexact results that
    // rounded up to minimum normal during gradual underflow.
    if ((original & 0x8000u) && ((status & 0x10u) || (magnitude && magnitude < normal))) {
        value &= sign;
        status |= 0x30u;
    }
    status |= original;
}

// One rounded binary32 or binary64 operation. Limit this path to finite inputs with
// masked exceptions, nearest rounding and gradual underflow. Host exception
// bits differ from MXCSR on Apple silicon.
template<class Word>
inline bool fused_scalar(Word& dst, Word lhs, Word rhs, uint32_t& mxcsr, bool accelerated=false) {
#pragma STDC FENV_ACCESS ON
    if ((mxcsr & ~63u) != 0x1f80) return false;
    using Float = std::conditional_t<sizeof(Word) == 8, double, float>;
    constexpr auto minimum = std::numeric_limits<Float>::min();
    bool denormal = false;
    for (auto word : {dst, lhs, rhs}) {
        const auto magnitude = word & (std::numeric_limits<Word>::max() >> 1);
        if (magnitude >= std::bit_cast<Word>(std::numeric_limits<Float>::infinity())) return false;
        if (magnitude && magnitude < std::bit_cast<Word>(minimum)) denormal = true;
    }
    // A later NaN takes precedence over a subnormal in either source.
    // Leave flags to the exceptional path until every input is finite.
    if (denormal) mxcsr |= 2;
    const Float a = std::bit_cast<Float>(dst), b = std::bit_cast<Float>(lhs);
    const Float c = std::bit_cast<Float>(rhs);
#if defined(__APPLE__) && defined(__aarch64__)
    // FPCR zero selects masked exceptions, nearest-even rounding, and
    // gradual underflow. Keep the host FPSR intact, including its QC bit.
    uint64_t fpcr;
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (accelerated && !fpcr) {
        uint64_t saved_status, status;
        Float rounded;
        // Select the scalar register width through the asm operand modifier.
#define PS5_FMADD(width) \
        asm volatile("mrs %0, fpsr\n\t" \
                     "msr fpsr, xzr\n\t" \
                     "fmadd %" width "2, %" width "3, %" width "4, %" width "5\n\t" \
                     "mrs %1, fpsr\n\t" \
                     "msr fpsr, %0" \
                     : "=&r"(saved_status), "=r"(status), "=w"(rounded) \
                     : "w"(a), "w"(b), "w"(c) \
                     : "memory")
        if constexpr (sizeof(Word) == 8) PS5_FMADD("d");
        else PS5_FMADD("s");
#undef PS5_FMADD
        constexpr uint64_t overflow = 1 << 2, inexact = 1 << 4;
        const auto bits = std::bit_cast<Word>(rounded);
        const auto magnitude = bits & (std::numeric_limits<Word>::max() >> 1);
        constexpr auto least_normal = std::bit_cast<Word>(minimum);
        // Only the inexact minimum-normal boundary needs the portable
        // rescaling check below to distinguish x86 tininess from ARM tininess.
        if (!(status & inexact) || magnitude != least_normal) {
            if (status & overflow) mxcsr |= 8;
            if (status & inexact) mxcsr |= magnitude < least_normal ? 48 : 32;
            dst = bits;
            return true;
        }
    }
#endif
    std::fenv_t saved;
    if (std::fegetenv(&saved) || std::fesetenv(FE_DFL_ENV)) return false;
    const Float result = std::fma(a, b, c);
    const auto flags = std::fetestexcept(FE_OVERFLOW | FE_INEXACT);
    // x86 tests tininess after rounding with an unbounded exponent. At
    // minimum normal, doubling the exact expression moves the rounding
    // boundary into the normal range. Scale the smaller factor to avoid
    // overflow. Keep the original result and inexact flag.
    bool tiny = std::fabs(result) < minimum;
    if ((flags & FE_INEXACT) && std::fabs(result) == minimum) {
        const Float scaled = std::fabs(a) < std::fabs(b)
            ? std::fma(2 * a, b, 2 * c) : std::fma(a, 2 * b, 2 * c);
        tiny = std::fabs(scaled) < 2 * minimum;
    }
    if (std::fesetenv(&saved)) return false;
    if (flags & FE_OVERFLOW) mxcsr |= 8;
    if (tiny && (flags & FE_INEXACT)) mxcsr |= 16;
    if (flags & FE_INEXACT) mxcsr |= 32;
    dst = std::bit_cast<Word>(result);
    return true;
}

// Masked FMA213 exceptional results. NaNs are selected in arithmetic
// operand order (VEX.vvvv, old destination, ModRM.rm). Classify through
// bit patterns so host NaN handling cannot change the result or FP state.
template<class Word>
inline bool fma213_nonfinite(Word& dst, Word lhs, Word rhs, uint32_t& mxcsr,
                             Word product_sign_flip, Word addend_sign_flip) {
    using Float = std::conditional_t<sizeof(Word) == 8, double, float>;
    constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
    constexpr auto infinity = std::bit_cast<Word>(std::numeric_limits<Float>::infinity());
    constexpr auto quiet = Word{1} << (std::numeric_limits<Float>::digits - 2);
    constexpr auto minimum = std::bit_cast<Word>(std::numeric_limits<Float>::min());
    auto magnitude = [](Word value) { return value & ~sign; };
    Word nan = 0;
    for (const auto operand : {lhs, dst, rhs}) {
        if (magnitude(operand) <= infinity) continue;
        if (!nan) nan = operand | quiet;
        if (!(operand & quiet)) mxcsr |= 1;
    }
    if (nan) {
        dst = nan;
        return true;
    }

    const auto a = magnitude(dst), b = magnitude(lhs), c = magnitude(rhs);
    if (a < infinity && b < infinity && c < infinity) return false;
    const bool infinite_product = a == infinity || b == infinity;
    const auto product_sign = ((dst ^ lhs) & sign) ^ product_sign_flip;
    const auto signed_addend = rhs ^ addend_sign_flip;
    if ((infinite_product && (!a || !b)) ||
        (infinite_product && c == infinity && (signed_addend & sign) != product_sign)) {
        mxcsr |= 1;
        dst = sign | infinity | quiet;
        return true;
    }
    for (const auto operand : {a, b, c})
        if (operand && operand < minimum) mxcsr |= 2;
    dst = infinite_product ? product_sign | infinity : signed_addend;
    return true;
}

} // namespace ps5::cpu
#include "vector_float.hpp"
namespace ps5::cpu {

// VEX3 + opcode + ModRM + SIB + disp32 + imm8.
inline constexpr unsigned checked_vex_max_size = 11;

// In each FMA3 order, low nibbles 6 and 7 alternate the addend sign.
// Nibbles 8..F encode fixed signs in bits 2:1 and scalar width in bit 0.
inline constexpr bool is_fma3_opcode(uint8_t opcode) {
    return opcode >= 0x96 && opcode <= 0xbf && (opcode & 15) >= 6;
}
inline constexpr bool scalar_fma(unsigned op) { return (op & 9) == 9; }
inline constexpr bool negate_product(unsigned op) { return (op & 12) == 12; }
inline constexpr bool subtract_addend(unsigned op, unsigned lane) {
    return op & 8 ? (op & 2) != 0 : ((op ^ lane) & 1) == 0;
}

template<class Word>
inline bool multiply_scalar(Word& dst, Word rhs, uint32_t& mxcsr, bool accelerated) {
    // Fusing a zero of the product's sign gives one rounded multiply,
    // including negative zero, with the same checked MXCSR handling.
    const auto zero = (dst ^ rhs) & (Word{1} << (sizeof(Word) * 8 - 1));
    if (!fused_scalar(dst, rhs, zero, mxcsr, accelerated)) {
        // The multiply selects the first source's NaN payload. Reuse the
        // bitwise exceptional path with that source in first position.
        if ((mxcsr & ~63u) != 0x1f80 ||
            !fma213_nonfinite(rhs, dst, zero, mxcsr, Word{}, Word{}))
            return false;
        dst = rhs;
    }
    return true;
}

#include "vector_double.hpp"
#include "vector_sqrt.hpp"

// Order the factors and addend once, before changing signs or selecting a
// NaN. The first factor has priority for NaN payloads in fma213_nonfinite.
template<class Word>
inline auto fma_operands(unsigned opcode, const Word* dst, const Word* a, const Word* b) {
    using Inputs = std::array<const Word*, 3>;
    switch (opcode >> 4) {
    case 9:  return Inputs{dst, b, a}; // 132
    case 10: return Inputs{a, dst, b}; // 213
    default: return Inputs{a, b, dst}; // 231
    }
}

// Both dispatchers stage the complete vector and MXCSR before publishing.
// For scalar FMA the remaining XMM lanes come from the old destination.
template<class Word>
inline bool fused_lanes(unsigned opcode, Word* dst, const Word* a, const Word* b,
                        unsigned count, uint32_t& mxcsr, bool accelerated, bool modes) {
    constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
    const Word product_sign_flip = negate_product(opcode) ? sign : 0;
    const auto [first, second, addend] = fma_operands(opcode, dst, a, b);
    for (unsigned i = 0; i < count; ++i) {
        Word x = second[i], y = first[i], z = addend[i];
        const Word addend_sign_flip = subtract_addend(opcode, i) ? sign : 0;
        const auto prior = mxcsr;
        prepare_scoped_fp(modes, mxcsr, x, y, z);
        if (!fma213_nonfinite(x, y, z, mxcsr, product_sign_flip, addend_sign_flip)) {
            x ^= product_sign_flip;
            if (!fused_scalar(x, y, z ^ addend_sign_flip, mxcsr, accelerated)) return false;
        }
        if (modes) finish_scoped_fp(x, mxcsr, prior);
        dst[i] = x;
    }
    return true;
}

template<class Word>
inline void select_lanes(unsigned opcode, unsigned predicate, Word* dst, const Word* rhs,
                         unsigned count, uint32_t& status) {
    // DAZ precedes comparison. FTZ must not flush a mask or a selected operand.
    for (unsigned i = 0; i < count; ++i) {
        const auto prior = status;
        auto right = rhs[i];
        prepare_scoped_fp(true, status, dst[i], right);
        dst[i] = detail::compare_binary(dst[i], right, opcode, status, predicate);
        status |= prior;
    }
}

inline uint32_t comiss_flags(uint32_t left, uint32_t right, uint32_t flags, uint32_t& status) {
    select_lanes(0x2f, 0, &left, &right, 1, status);
    return (flags & ~0x8d5u) | left;
}

inline VectorStep vector_step(uc_engine* uc, auto& memory, uint64_t pc, unsigned decoded_size = 0,
                              bool accelerated=false, bool scoped_vdivss=false) {
    using Vector = std::array<uint32_t, 8>;
    auto read = [&](int id, auto& value) { return uc_reg_read(uc, id, &value) == UC_ERR_OK; };
    auto write = [&](int id, const auto& value) { return uc_reg_write(uc, id, &value) == UC_ERR_OK; };
    constexpr VectorStep delegate{0, {}, nullptr};
    std::array<uint8_t, checked_vex_max_size> op{};
    auto fetch = [&](size_t n) { return memory.fetch(pc, std::span(op).first(n)) == CopyResult::ok; };
    if (!fetch(3) || (op[0] != 0xc5 && op[0] != 0xc4)) return delegate;
    if (op[0] == 0xc5 && op[1] == 0xf8 && op[2] == 0x77) {
        if (decoded_size && decoded_size != 3) return {};
        if (!accelerated) {
            for (int i = 0; i < 16; ++i) {
                Vector lanes{};
                if (!read(UC_X86_REG_XMM0 + i, lanes) || !write(UC_X86_REG_YMM0 + i, lanes)) return {};
            }
            return {pc + 3};
        }
        std::array<std::array<uint64_t, 4>, 16> lanes;
        std::array<int, lanes.size()> regs;
        std::array<void*, lanes.size()> values;
        for (int i = 0; i < 16; ++i) {
            regs[i] = UC_X86_REG_YMM0 + i;
            values[i] = lanes[i].data();
        }
        if (uc_reg_read_batch(uc, regs.data(), values.data(), regs.size()) != UC_ERR_OK) return {};
        // Compact the writes. A YMM write only replaces the register
        // bits, so lanes already cleared by an earlier VEX op need no write.
        int writes = 0;
        for (int i = 0; i < 16; ++i) {
            if ((lanes[i][2] | lanes[i][3]) == 0) continue;
            lanes[i][2] = lanes[i][3] = 0;
            regs[writes] = UC_X86_REG_YMM0 + i;
            values[writes++] = lanes[i].data();
        }
        if (writes && uc_reg_write_batch(uc, regs.data(), values.data(), writes) != UC_ERR_OK) return {};
        return {pc + 3};
    }

    const bool vex3 = op[0] == 0xc4;
    const unsigned prefix = vex3 ? 3 : 2;
    if (!fetch(prefix + 2)) return delegate;
    const auto map = vex3 ? op[1] & 31 : 1;
    const auto control = op[prefix - 1];
    const auto opcode = op[prefix], modrm = op[prefix + 1];
    const int mod = modrm >> 6, low = modrm & 7;
    const int reg = ((modrm >> 3) & 7) | ((~op[1] & 128) >> 4);
    const int rm = low | (vex3 ? (~op[1] & 32) >> 2 : 0);
    const int lhs = (~control & 120) >> 3;
    const auto pp = control & 3;
    const bool wide = control & 4;
    const bool w = vex3 && (control & 128);
    const bool relative = mod == 0 && low == 5;
    const bool direct = mod == 3;
    const bool extended_index = vex3 && !(op[1] & 64);
    const bool sib = !direct && low == 4;
    // Unicorn leaves YMMH0 stale on VPCMPISTRM and misses ordered prefix
    // matches at the register boundary. Handle the three register forms.
    if (map == 3 && pp == 1 && opcode >= 0x61 && opcode <= 0x63 && direct && !w) {
        if (wide || lhs) return {};
        constexpr unsigned size = 6;
        if (decoded_size && decoded_size != size) return delegate;
        if (!fetch(size)) return {};
        alignas(uint64_t) Vector a{}, b{};
        uint32_t flags{};
        if (!read(UC_X86_REG_XMM0 + reg, a) || !read(UC_X86_REG_XMM0 + rm, b) ||
            !read(UC_X86_REG_EFLAGS, flags)) return {};
        detail::StringResult cmp;
        if (opcode == 0x61) {
            uint32_t na{}, nb{};
            if (!read(UC_X86_REG_EAX, na) || !read(UC_X86_REG_EDX, nb)) return {};
            cmp = detail::string_compare<true>(op[5], a.data(), b.data(), flags, na, nb);
        } else {
            cmp = detail::string_compare(op[5], a.data(), b.data(), flags);
        }
        if (opcode == 0x62) {
            alignas(uint64_t) Vector value{};
            std::memcpy(value.data(), cmp.mask().data(), 16);
            if (!write(UC_X86_REG_YMM0, value)) return {};
        } else if (!write(UC_X86_REG_RCX, uint64_t(cmp.index()))) return {};
        if (!write(UC_X86_REG_EFLAGS, cmp.flags)) return {};
        return {pc + size};
    }
    // Only direct decrypt rounds retain the checked SSE contract.
    // Encryption and memory rounds read the explicit VEX first source.
    const bool imc = map == 2 && opcode == 0xdb;
    const bool assist = map == 3 && opcode == 0xdf && direct;
    const bool clmul = map == 3 && opcode == 0x44;
    const bool crypto = pp == 1 && (imc || assist || clmul ||
        (map == 2 && opcode >= 0xdc && opcode <= (direct ? 0xdd : 0xdf)));
    const auto crypto_op = vex128::Op((map << 8) | opcode);
    if (crypto && (wide || w || ((imc || assist) && lhs) || !vex128::guest.supports(crypto_op))) return {};
    if (crypto && !vex128::available) return delegate;
    // Register VMOVSS/SD takes the scalar from ModRM, merges the remaining
    // XMM lanes from VEX.vvvv and clears YMMH. Opcode 11 reverses the
    // ModRM source and destination. Snapshot both before any aliasing write.
    if (direct && map == 1 && !wide && pp >= 2 && (opcode == 0x10 || opcode == 0x11)) {
        if (decoded_size && decoded_size != prefix + 2) return delegate;
        const int source = opcode == 0x10 ? rm : reg;
        const int destination = opcode == 0x10 ? reg : rm;
        alignas(uint64_t) Vector merged{}, scalar{};
        if (!read(UC_X86_REG_XMM0 + lhs, merged) || !read(UC_X86_REG_XMM0 + source, scalar))
            return {};
        std::copy_n(scalar.begin(), pp == 2 ? 1 : 2, merged.begin());
        if (!write(UC_X86_REG_YMM0 + destination, merged)) return {};
        return {pc + prefix + 2};
    }
    const bool comiss = map == 1 && !pp && opcode == 0x2f;
    if (comiss && (lhs || wide)) return {};
    // The unscoped XMM path retains the pinned SSE compatibility contract.
    const bool select_fp = scoped_vdivss && map == 1 && (pp == 1 || (pp >= 2 && !wide)) &&
                           (opcode == 0x5d || opcode == 0x5f || opcode == 0xc2);
    const bool scalar_double = map == 1 && pp == 3 && !wide &&
        (opcode == 0x58 || opcode == 0x59 || opcode == 0x5c || opcode == 0x5e);
    const bool scalar_divide = scoped_vdivss && map == 1 && pp == 2 && !wide && opcode == 0x5e;
    const bool scalar_binary = map == 1 && pp == 2 && !wide &&
        (opcode == 0x5c || scalar_divide || ((vex3 || !direct) && (opcode == 0x58 || opcode == 0x59)));
    const bool fma = map == 2 && pp == 1 && is_fma3_opcode(opcode) && (!wide || !scalar_fma(opcode));
    const bool round_packed = map == 3 && (wide || scoped_vdivss) && (opcode == 0x08 || opcode == 0x09);
    if (round_packed && (pp != 1 || lhs)) return {};
    // Delegated register forms keep their pinned SSE behavior. Memory
    // forms must read only the low element and merge from VEX.vvvv.
    const bool round_scalar = !direct && !wide && map == 3 && pp == 1 && (opcode == 0x0a || opcode == 0x0b);
    const bool widen_scalar = !direct && !wide && map == 1 && pp == 2 && opcode == 0x5a;
    const bool rounding = round_packed || round_scalar;
    const bool to_half = map == 3 && opcode == 0x1d;
    const bool from_half = map == 2 && opcode == 0x13;
    if ((to_half || from_half) && (pp != 1 || w || lhs)) return {};
    const bool truncate_pd = map == 1 && opcode == 0xe6 && pp == 1 && (wide || scoped_vdivss);
    const bool double_convert = truncate_pd || (map == 1 && ((pp == 2 && opcode == 0xe6) || (pp <= 1 && opcode == 0x5a)));
    const bool widen_ps = double_convert && !pp;
    const bool double_binary = map == 1 && pp == 1 &&
        (opcode == 0x58 || opcode == 0x59 || opcode == 0x5c || opcode == 0x5e || opcode == 0xd0);
    const bool float_convert = map == 1 && opcode == 0x5b &&
        ((wide && pp <= 2) || (scoped_vdivss && (pp == 2 || (!pp && !direct))));
    const bool dot = map == 3 && pp == 1 && !wide && opcode == 0x40;
    const bool addsub_ps = map == 1 && pp == 3 && opcode == 0xd0;
    const bool float_binary = dot || addsub_ps || (map == 1 && !pp &&
        (opcode == 0x58 || opcode == 0x59 || opcode == 0x5c ||
         (scoped_vdivss && (opcode == 0x5d || opcode == 0x5e)) ||
         ((wide || scoped_vdivss) && (opcode == 0x5f || opcode == 0xc2))));
    const bool packed_and_not = map == 1 &&
        ((pp == 1 && opcode == 0xdf) || (pp <= 1 && opcode == 0x55));
    const bool float_xor = map == 1 && pp <= 1 && opcode == 0x57;
    const bool packed_xor = map == 1 && pp == 1 && opcode == 0xef;
    // Streaming operations use the same aligned, checked transfers as
    // VMOVAPS on serialized RAM. The cache hint has no visible data effect.
    const bool streaming_store = map == 1 &&
        ((opcode == 0x2b && pp <= 1) || (opcode == 0xe7 && pp == 1));
    const bool streaming_load = map == 2 && pp == 1 && opcode == 0x2a; // VMOVNTDQA
    if ((streaming_store || streaming_load) && direct) return {};
    const bool aligned_integer_move = map == 1 && pp == 1 && (opcode == 0x6f || opcode == 0x7f);
    const bool aligned_move = streaming_store || streaming_load || aligned_integer_move ||
        (map == 1 && pp <= 1 && (opcode == 0x28 || opcode == 0x29));
    const bool scalar_memory_move = map == 1 && !direct && !wide && pp >= 2 &&
        (opcode == 0x10 || opcode == 0x11);
    // Preflight the whole eight-byte store, including SIB addressing.
    const bool half_store = map == 1 && pp <= 1 && (opcode == 0x13 || opcode == 0x17);
    if (half_store && (direct || lhs || wide)) return {};
    const bool checked_move = aligned_move || scalar_memory_move || (map == 1 &&
        ((pp <= 1 && (opcode == 0x10 || opcode == 0x11)) ||
         (pp == 2 && (opcode == 0x6f || opcode == 0x7f))));
    const bool permute32 = map == 2 && pp == 1 && !w && wide && (opcode == 0x16 || opcode == 0x36);
    // Immediate VPERMQ and VPERMPD rearrange identical 64-bit lanes.
    const bool permute64 = map == 3 && pp == 1 && w && wide && (opcode == 0 || opcode == 1);
    // VPAND and VANDPS/PD operate on bits without FP exceptions or conversion.
    const bool packed_and = map == 1 &&
        ((pp == 1 && opcode == 0xdb) || (pp <= 1 && opcode == 0x54));
    const bool load_dword = map == 1 && pp == 1 && !w && !wide && opcode == 0x6e;
    const bool pack_unsigned_words = map == 2 && pp == 1 && opcode == 0x2b;
    const bool wrapping = map == 1 && pp == 1 &&
        ((opcode >= 0xf8 && opcode <= 0xfe) || opcode == 0xd4);
    const bool unpack_small = map == 1 && pp == 1 && (opcode & 0xf6) == 0x60; // VPUNPCKL/HBW, VPUNPCKL/HWD
    const bool unpack_low_ps = map == 1 && ((!pp && opcode == 0x14) || (pp == 1 && opcode == 0x62));
    const bool unpack_high = map == 1 && ((!pp && opcode == 0x15) || (pp == 1 && opcode == 0x6a));
    const bool absolute = map == 2 && pp == 1 && opcode >= 0x1c && opcode <= 0x1e;
    const bool min_position = map == 2 && pp == 1 && opcode == 0x41;
    if ((absolute && lhs) || (min_position && (wide || lhs))) return {};
    const bool average = map == 1 && pp == 1 && (opcode == 0xe0 || opcode == 0xe3);
    const bool saturating = map == 1 && pp == 1 && (opcode == 0xd8 || opcode == 0xd9 || opcode == 0xdc);
    const bool sad_bytes = map == 1 && pp == 1 && opcode == 0xf6;
    const bool packed_or = map == 1 && ((pp <= 1 && opcode == 0x56) || (pp == 1 && opcode == 0xeb));
    const bool sign_bytes = map == 2 && pp == 1 && opcode == 0x08;
    const bool paired = map == 2 && pp == 1 && (opcode == 0x01 || opcode == 0x04 || opcode == 0x06);
    const bool test_signs = map == 2 && (opcode == 0x0e || opcode == 0x0f);
    if (test_signs && (pp != 1 || w)) return {};
    const bool test_bits = test_signs || (map == 2 && pp == 1 && opcode == 0x17);
    // VPMOVSX* and VPMOVZX* share the low opcode nibble and exact source widths.
    const bool widen = map == 2 && pp == 1 && (opcode & 0xe0) == 0x20 && (opcode & 15) <= 5;
    const bool horizontal = map == 1 && (pp == 1 || pp == 3) && (opcode == 0x7c || opcode == 0x7d);
    const bool permute_halves = map == 3 && (opcode == 0x06 || opcode == 0x46);
    if (permute_halves && (pp != 1 || w || !wide)) return {};
    const bool lane_permute = map == 2 && (opcode == 0x0c || opcode == 0x0d);
    if (lane_permute && (pp != 1 || w)) return {};
    const bool integer_fp = scoped_vdivss && map == 1 &&
        ((pp == 3 && opcode == 0x2c) || (opcode == 0x2d && !w && (pp == 2 || (pp == 3 && direct))));
    if (integer_fp && (wide || lhs)) return {};
    const bool scoped_convert = scoped_vdivss && map == 1 && pp == 2 && !w && !wide && opcode == 0x2a;
    if ((widen || test_bits) && lhs) return {};
    const bool multiply_even = pp == 1 && ((map == 1 && opcode == 0xf4) || (map == 2 && opcode == 0x28));
    const bool variable_shift = map == 2 && pp == 1 &&
        (opcode == 0x47 || opcode == 0x45 || (!w && opcode == 0x46));
    const bool shared_shift = map == 1 && pp == 1 &&
        ((opcode >= 0xd1 && opcode <= 0xd3) || opcode == 0xe1 || opcode == 0xe2 ||
         (opcode >= 0xf1 && opcode <= 0xf3));
    const bool word_product = map == 1 && pp == 1 &&
        (opcode == 0xd5 || opcode == 0xe4 || opcode == 0xe5 || opcode == 0xf5);
    const bool byte_shift = map == 1 && pp == 1 && direct && opcode == 0x73 &&
        ((reg & 7) == 3 || (reg & 7) == 7);
    const bool packed_shuffle = map == 1 && opcode == 0x70;
    if (packed_shuffle && (!pp || lhs)) return {};
    const bool pack_signed = map == 1 && pp == 1 && (opcode == 0x6b || opcode == 0x63);
    const bool pack_unsigned = map == 1 && pp == 1 && opcode == 0x67;
    // AnyPS5 7251c7a8 Avx2TwinLowering.cpp: VEX.256.66.0F3A.W0 39.
    // VEXTRACTF128 and VEXTRACTI128 copy the same 128 bits without conversion.
    const bool extract_lane = map == 3 && pp == 1 && wide && !w && (opcode == 0x19 || opcode == 0x39);
    const bool integer_equal = pp == 1 && ((map == 1 && opcode >= 0x74 && opcode <= 0x76) ||
                                           (map == 2 && opcode == 0x29));
    const bool integer_greater = pp == 1 && ((map == 1 && opcode >= 0x64 && opcode <= 0x66) ||
                                             (map == 2 && opcode == 0x37));
    const bool minmax = pp == 1 && ((map == 2 && opcode >= 0x38 && opcode <= 0x3f) ||
        (map == 1 && (opcode == 0xda || opcode == 0xde || opcode == 0xea || opcode == 0xee)));
    const bool multiply_low = map == 2 && pp == 1 && opcode == 0x40;
    const bool horizontal_add = map == 2 && pp == 1 && opcode == 0x02;
    // VPEXTRW 0F C5 reverses the ModRM operands and only accepts registers.
    const bool extract_small = pp == 1 && !wide && !lhs &&
        ((map == 3 && !w && (opcode == 0x14 || opcode == 0x15)) ||
         (map == 1 && direct && opcode == 0xc5));
    const bool broadcast_scalar = map == 2 && pp == 1 && !w &&
        (opcode == 0x18 || opcode == 0x58 || opcode == 0x78 || opcode == 0x79);
    const bool broadcast_q = map == 2 && pp == 1 && !w && !lhs && (opcode == 0x59 || (wide && opcode == 0x19));
    const bool unpack_q = map == 1 && pp == 1 &&
        (opcode == 0x14 || opcode == 0x15 || opcode == 0x6c || opcode == 0x6d);
    const bool shuffle_bytes = map == 2 && pp == 1 && opcode == 0x00;
    const bool shuffle_ps = map == 3 && pp == 1 && !w && !lhs && opcode == 0x04;
    const bool mix_pd = map == 1 && pp == 1 && opcode == 0xc6;
    const bool shuffle_pd = mix_pd || (map == 3 && pp == 1 && !w && !lhs && opcode == 0x05);
    // VPINSRB/W/D/Q share the same insertion. Only D/Q use VEX.W.
    const bool insert_word = map == 1 && pp == 1 && !wide && opcode == 0xc4;
    const bool insert_integer = insert_word || (map == 3 && pp == 1 && !wide &&
                                (opcode == 0x22 || (!w && opcode == 0x20)));
    const bool extract = map == 3 && pp == 1 && !wide && !lhs &&
                         (opcode == 0x16 || (opcode == 0x17 && !w));
    // Do not delegate malformed insert/extract instructions to the host
    // decoder, which can execute a reserved encoding as a legacy form.
    if (pp == 1 && ((map == 1 && opcode == 0xc4 && !insert_word) ||
                    (map == 1 && opcode == 0xc5 && !extract_small) ||
                    (map == 3 && opcode == 0x15 && !extract_small) ||
                    (map == 3 && (opcode == 0x16 || opcode == 0x17) && !extract) ||
                    (map == 3 && (opcode == 0x20 || opcode == 0x22) && !insert_integer))) return {};
    const bool insert_ps = map == 3 && pp == 1 && !w && !wide && opcode == 0x21;
    // VINSERTF128 and VINSERTI128 copy the same 128 bits without conversion.
    const bool insert_half = map == 3 && pp == 1 && !w && wide && (opcode == 0x18 || opcode == 0x38);
    const bool align_right = map == 3 && pp == 1 && opcode == 0x0f;
    const bool mix_ps = map == 1 && pp == 0 && opcode == 0xc6;
    // VMOVLPS/LPD and VMOVHPS/HPD memory loads take their other half
    // from VEX.vvvv. The register encodings have distinct semantics.
    const bool half_move = map == 1 && pp <= 1 && (opcode == 0x12 || opcode == 0x16);
    if (half_move && (wide || (direct && pp == 1))) return {};
    const bool merge_memory = half_move && !direct;
    const bool duplicate_float = map == 1 &&
        ((pp == 2 && opcode == 0x16) || (pp >= 2 && opcode == 0x12));
    if (duplicate_float && lhs) return {};
    const bool move_qword = map == 1 && ((pp == 2 && opcode == 0x7e) ||
        (pp == 1 && (opcode == 0xd6 || (w && (opcode == 0x6e || opcode == 0x7e)))));
    // VPBLENDD and VBLENDPS use one immediate bit per dword, VBLENDPD
    // one per qword. The mask spans both 128-bit halves without repeating.
    // VPBLENDW repeats its eight word selectors per lane and ignores W.
    const bool blend_immediate = map == 3 && pp == 1 &&
        (opcode == 0x0e || (!w && (opcode == 0x02 || opcode == 0x0c || opcode == 0x0d)));
    // VBLENDVPS, VBLENDVPD and VPBLENDVB consume a full register or m128/m256
    // operand, even when no element is selected by the mask.
    const bool blend_variable = map == 3 && pp == 1 && !w && (opcode == 0x4a || opcode == 0x4b || opcode == 0x4c);
    // VBROADCASTF128 and VBROADCASTI128 duplicate the same checked m128 bits.
    const bool broadcast_half = map == 2 && (opcode == 0x1a || opcode == 0x5a);
    if (broadcast_half && (pp != 1 || w || !wide || direct || lhs)) return {};
    const bool square_root = map == 1 && opcode == 0x51 && pp != 2 && (!direct || wide || scoped_vdivss);
    if (square_root && (pp == 3 ? wide : lhs != 0)) return {};
    const bool reciprocal = map == 1 && (!pp || (pp == 2 && !wide)) &&
                            (opcode == 0x52 || opcode == 0x53);
    // VMASKMOVPS/PD encode lane width in the opcode, VPMASKMOVD/Q in W.
    const bool mask_float = map == 2 && pp == 1 && opcode >= 0x2c && opcode <= 0x2f;
    const bool mask_move = mask_float || (map == 2 && pp == 1 && (opcode == 0x8c || opcode == 0x8e));
    if ((reciprocal && !pp && lhs) || (mask_move && direct) || (mask_float && w)) return {};
    if ((sib || extended_index) && !crypto && !rounding && !widen_scalar && !to_half && !from_half &&
        !square_root && !reciprocal && !mask_move &&
        !packed_or && !sign_bytes && !paired && !test_bits && !widen && !horizontal && !lane_permute && !permute_halves && !integer_fp && !scoped_convert &&
        !comiss && !select_fp && !scalar_binary && !scalar_double && !fma && !double_convert && !double_binary && !float_convert && !float_binary && !packed_and_not && !float_xor && !checked_move && !packed_and && !permute32 && !permute64 &&
        !packed_xor && !move_qword && !load_dword && !insert_integer && !extract && !multiply_even &&
        !pack_signed && !pack_unsigned && !pack_unsigned_words && !wrapping && !extract_lane && !shuffle_ps && !blend_immediate && !broadcast_half &&
        !absolute && !min_position && !average && !saturating &&
        !minmax && !multiply_low && !word_product && !horizontal_add && !unpack_small && !unpack_low_ps && !unpack_high && !sad_bytes && !variable_shift && !shared_shift &&
        !packed_shuffle && !align_right && !shuffle_pd && !insert_ps && !insert_half && !mix_ps &&
        !merge_memory && !half_store && !duplicate_float && !broadcast_q && !broadcast_scalar && !unpack_q &&
        !shuffle_bytes && !integer_equal && !integer_greater && !extract_small && !blend_variable) return delegate;
    // Rewriting MXCSR also refreshes Unicorn's rounding and flush controls.
    // Only sticky flags can change in these scalar corrections.
    auto commit_scalar = [&](void* lanes, uint32_t mxcsr, uint32_t original) {
#ifdef UC_X86_SCALAR_REGS
        if (accelerated && direct_scalar_regs() &&
            uc_x86_write_scalar_regs(uc, reg, lanes, mxcsr, !reuse_mxcsr || mxcsr != original)) return true;
#endif
        if (reuse_mxcsr && accelerated && mxcsr == original) return uc_reg_write(uc, UC_X86_REG_YMM0 + reg, lanes) == UC_ERR_OK;
        const int outputs[]{UC_X86_REG_MXCSR, UC_X86_REG_YMM0 + reg};
        void* values[]{&mxcsr, lanes};
        return uc_reg_write_batch(uc, outputs, values, 2) == UC_ERR_OK;
    };
    // Unicorn treats these register forms as destructive SSE. Snapshot both
    // operands before writing, including when the destination is the RHS.
    if (!vex3 && (pp == 2 || pp == 3) && !wide && direct && opcode == 0x59) {
        if (decoded_size && decoded_size != 4) return delegate;
        auto multiply = [&]<typename Word>(Word) -> VectorStep {
            alignas(uint64_t) std::array<Word, 32 / sizeof(Word)> dst{};
            alignas(uint64_t) std::array<Word, 16 / sizeof(Word)> rhs{};
            uint32_t mxcsr{};
            const int inputs[]{UC_X86_REG_XMM0 + lhs, UC_X86_REG_XMM0 + rm, UC_X86_REG_MXCSR};
            void* sources[]{dst.data(), rhs.data(), &mxcsr};
            if (!try_read_scalar_regs(accelerated, uc, mxcsr, lhs, dst.data(), rm, rhs.data()) &&
                uc_reg_read_batch(uc, inputs, sources, 3) != UC_ERR_OK) return {};
            const auto original = mxcsr;
            const bool modes = prepare_scoped_fp(scoped_vdivss, mxcsr, dst[0], rhs[0]);
            if (modes && (mxcsr & ~63u) != 0x1f80) return {0, {}, sizeof(Word) == 8 ? "unsupported_vmulsd" : "unsupported_scoped_ss_mxcsr"};
            if (!multiply_scalar(dst[0], rhs[0], mxcsr, accelerated))
                return {0, {}, sizeof(Word) == 8 ? "unsupported_vmulsd" : "unsupported_vmulss"};
            if (modes) finish_scoped_fp(dst[0], mxcsr, original);
            if (!commit_scalar(dst.data(), mxcsr, original)) return {};
            return {pc + 4};
        };
        return pp == 3 ? multiply(uint64_t{}) : multiply(uint32_t{});
    }
    constexpr int bases[]{UC_X86_REG_RAX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RBX,
                          UC_X86_REG_RSP, UC_X86_REG_RBP, UC_X86_REG_RSI, UC_X86_REG_RDI,
                          UC_X86_REG_R8, UC_X86_REG_R9, UC_X86_REG_R10, UC_X86_REG_R11,
                          UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15};
    using Kind = detail::VectorKind;
    Kind kind;
    unsigned length = wide ? 32 : 16;
    if (to_half || from_half) {
        kind = Kind::load;
        length /= 2;
    } else if (widen) {
        // BW, BD, BQ, WD, WQ, DQ in opcode order. Never fetch a full XMM
        // from guest memory for a narrower input.
        constexpr unsigned ratios[]{2, 4, 8, 2, 4, 2};
        kind = Kind::widen;
        length /= ratios[opcode & 15];
    } else if (integer_fp) {
        kind = Kind::load;
        length = pp == 2 ? 4 : 8;
    } else if (scoped_convert) {
        kind = Kind::insert;
        length = 4;
    } else if (packed_or) {
        kind = Kind::bit_or;
    } else if (round_scalar || widen_scalar || square_root || reciprocal) {
        kind = Kind::load;
        if (round_scalar) length = opcode == 0x0b ? 8 : 4;
        else if (pp >= 2) length = pp == 3 ? 8 : 4;
    } else if (crypto || absolute || min_position || average || saturating || align_right || round_packed ||
               mask_move || sign_bytes || paired || test_bits || horizontal || lane_permute || permute_halves) {
        kind = Kind::load;
    } else if (comiss) {
        kind = Kind::load;
        length = 4;
    } else if (scalar_binary || scalar_double || select_fp) {
        kind = Kind::float_lanes;
        if (pp >= 2) length = pp == 3 ? 8 : 4;
    } else if (fma) {
        kind = Kind::float_lanes;
        if (scalar_fma(opcode)) length = w ? 8 : 4;
    } else if (double_convert || double_binary) {
        if (double_convert && lhs) return {};
        if ((opcode == 0xe6 && !truncate_pd) || widen_ps) length /= 2;
        kind = Kind::float_lanes;
    } else if (float_convert || float_binary) {
        if (float_convert && lhs) return {};
        kind = Kind::float_lanes;
    } else if (merge_memory) {
        kind = Kind::load;
        length = 8;
    } else if (checked_move) {
        if (lhs) return {};
        if (scalar_memory_move) length = pp == 2 ? 4 : 8;
        kind = streaming_store || opcode == 0x7f || opcode == 0x11 || opcode == 0x29 ? Kind::store : Kind::load;
    } else if (unpack_small) {
        if (opcode & 1) kind = opcode & 8 ? Kind::unpack_high_words : Kind::unpack_low_words;
        else kind = opcode & 8 ? Kind::unpack_high_bytes : Kind::unpack_low_bytes;
    } else if (unpack_low_ps || unpack_high) {
        kind = unpack_high ? Kind::unpack_high : Kind::unpack_low;
    } else if (sad_bytes) {
        kind = Kind::sad_bytes;
    } else if (half_store) {
        kind = Kind::store; // VMOVLPS/LPD or VMOVHPS/HPD m64, xmm
        length = 8;
    } else if (map == 1 && pp == 1 && w && direct && (opcode == 0x6e || opcode == 0x7e)) {
        if (lhs || wide) return {};
        kind = opcode == 0x6e ? Kind::from_gpr : Kind::to_gpr;
        length = 8;
    } else if (move_qword) {
        if (lhs || wide) return {};
        if (direct) {
            // VMOVQ register forms clear bits 255:64 even for an in-place move.
            if (decoded_size && decoded_size != prefix + 2) return delegate;
            const bool reverse = opcode == 0xd6;
            alignas(uint64_t) Vector source{}, result{};
            if (!read(UC_X86_REG_XMM0 + (reverse ? reg : rm), source)) return {};
            std::copy_n(source.begin(), 2, result.begin());
            if (!write(UC_X86_REG_YMM0 + (reverse ? rm : reg), result)) return {};
            return {pc + prefix + 2};
        }
        kind = opcode == 0xd6 || (pp == 1 && opcode == 0x7e) ? Kind::store : Kind::load;
        length = 8;
    } else if (map == 1 && pp == 1 && opcode == 0x6e && !w) {
        if (lhs || wide) return {};
        kind = direct ? Kind::from_gpr : Kind::load;
        length = 4;
    } else if (integer_equal) {
        kind = opcode == 0x74 ? Kind::equal_bytes : opcode == 0x75 ? Kind::equal_words :
               opcode == 0x76 ? Kind::equal : Kind::equal_qwords;
    } else if (integer_greater) {
        kind = Kind::greater_signed;
    } else if (extract_small) {
        kind = Kind::extract_small;
        length = opcode == 0x14 ? 1 : 2;
    } else if (extract_lane) {
        if (lhs) return {};
        kind = Kind::extract_lane128;
        length = 16;
    } else if (pack_unsigned_words) {
        kind = Kind::pack_unsigned_words;
    } else if (wrapping) {
        switch (opcode) {
        case 0xf8: kind = Kind::subtract_bytes; break;
        case 0xf9: kind = Kind::subtract_words; break;
        case 0xfa: kind = Kind::subtract; break;
        case 0xfb: kind = Kind::subtract_qwords; break;
        case 0xfc: kind = Kind::add_bytes; break;
        case 0xfd: kind = Kind::add_words; break;
        case 0xfe: kind = Kind::add; break;
        case 0xd4: kind = Kind::add_qwords; break;
        default: return {};
        }
    } else if (multiply_even) {
        kind = Kind::multiply_even;
    } else if (pack_unsigned) {
        kind = Kind::pack_unsigned_bytes;
    } else if (permute64) {
        if (lhs) return {};
        kind = Kind::permute_qwords;
    } else if (minmax) {
        // Keep the NEON fast path for unsigned dwords.
        kind = opcode == 0x3b ? Kind::minimum : opcode == 0x3f ? Kind::maximum : Kind::minmax;
    } else if (multiply_low || horizontal_add) {
        kind = multiply_low ? Kind::multiply_low : Kind::horizontal_add;
    } else if (pack_signed) {
        kind = opcode == 0x6b ? Kind::pack_dwords : Kind::pack_words;
    } else if (word_product) {
        kind = Kind::word_product;
    } else if (byte_shift || (map == 1 && pp == 1 && direct && opcode >= 0x71 && opcode <= 0x73 &&
               ((reg & 7) == 6 || (reg & 7) == 2 ||
                ((reg & 7) == 4 && opcode != 0x73)))) {
        kind = Kind::shift_words; // Packed immediate shifts: VEX.vvvv is the destination.
    } else if (broadcast_half) {
        kind = Kind::broadcast_lane;
        length = 16;
    } else if (broadcast_scalar) {
        if (lhs) return {};
        kind = Kind::broadcast; // VPBROADCASTB/W/D or VBROADCASTSS
        length = opcode == 0x78 ? 1 : opcode == 0x79 ? 2 : 4;
    } else if (blend_variable) {
        kind = Kind::blend;
    } else if (insert_integer) {
        kind = Kind::insert;
        length = insert_word ? 2 : opcode == 0x20 ? 1 : w ? 8 : 4;
    } else if (extract) {
        // VEXTRACTPS transfers the selected raw dword like VPEXTRD.
        kind = Kind::extract;
        length = w ? 8 : 4;
    } else if (map == 1 && direct && !lhs && ((pp <= 1 && opcode == 0x50) || (pp == 1 && opcode == 0xd7))) {
        kind = Kind::mask_to_gpr; // VMOVMSKPS / VMOVMSKPD / VPMOVMSKB
    } else if (shuffle_bytes || permute32) {
        kind = Kind::shuffle_bytes;
    } else if (broadcast_q) {
        kind = Kind::broadcast_qword;
        length = 8;
    } else if (unpack_q || (map == 1 && !pp && opcode == 0x16 && direct && !wide)) {
        // VMOVLHPS has the same low-qword interleave on XMM registers.
        kind = Kind::unpack_qword;
    } else if (shuffle_pd) {
        kind = Kind::shuffle_pairs;
    } else if (insert_ps) {
        kind = Kind::insert_word;
        length = 4;
    } else if (insert_half) {
        kind = Kind::insert_half;
        length = 16;
    } else if (mix_ps) {
        kind = Kind::mix;
    } else if (duplicate_float) {
        kind = Kind::duplicate_float;
        if (pp == 3 && !wide) length = 8; // Only VMOVDDUP xmm,m64 reads just one qword.
    } else if (blend_immediate) {
        kind = Kind::blend_immediate;
    } else if (shuffle_ps || packed_shuffle) {
        kind = Kind::shuffle;
    } else if (packed_and) {
        kind = Kind::bit_and;
    } else if (map == 1 && pp == 1 && opcode == 0x7e && direct) {
        if (lhs || wide) return {};
        kind = Kind::to_gpr;
    } else if (packed_xor || float_xor) {
        kind = Kind::xor_bits; // VXORPS/VXORPD register or VPXOR xmm/ymm, xmm/ymm, xmm/ymm/mem
    } else if (packed_and_not) {
        kind = Kind::and_not;
    } else if (shared_shift) {
        if (opcode == 0xd3 || opcode == 0xf3) kind = Kind::variable_qword_shift;
        else if (opcode & 1) kind = Kind::shared_word_shift;
        else if (opcode == 0xe2) kind = Kind::arithmetic_dword_shift;
        else kind = opcode == 0xf2 ? Kind::shift_left : Kind::shift_right;
        length = 16; // XMM/m128 count operand even for a YMM result.
    } else if (variable_shift) {
        if (opcode == 0x46) kind = Kind::arithmetic_dword_shift;
        else kind = w ? Kind::variable_qword_shift : opcode == 0x47 ? Kind::shift_left : Kind::shift_right;
    } else return delegate;

    if (sib && !fetch(prefix + 3)) return {};
    const auto operand = op[prefix + 2];
    const bool no_base = sib && mod == 0 && (operand & 7) == 5;
    const unsigned displacement = relative || no_base || mod == 2 ? 4 : mod == 1 ? 1 : 0;
    const bool immediate = (crypto && map == 3) || align_right || dot || rounding || to_half ||
                           ((float_binary || select_fp) && opcode == 0xc2) || extract_small ||
                           insert_integer || kind == Kind::extract || kind == Kind::extract_lane128 ||
                           kind == Kind::shuffle || kind == Kind::blend || kind == Kind::blend_immediate ||
                           kind == Kind::permute_qwords || kind == Kind::shift_words ||
                           shuffle_pd || insert_ps || insert_half || permute_halves || mix_ps;
    const unsigned size = prefix + 2 + sib + displacement + immediate;
    // Invalid translations may first report just the prefix and opcode.
    // Let the invalid-instruction path fetch the full operand exactly once.
    if (size > op.size()) return {};
    if (decoded_size && size != decoded_size) return delegate;
    if ((sib || displacement || immediate) && !fetch(size)) return {};
    const auto next = pc + size;
    alignas(uint64_t) Vector value{}, rhs{};
    const unsigned selector = immediate ? op[size - 1] : 0;
    if (kind == Kind::from_gpr) {
        uint64_t source{};
        if (!read(bases[rm], source)) return {};
        value[0] = static_cast<uint32_t>(source);
        if (length == 8) value[1] = source >> 32;
        if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
        return {next};
    }
    if (kind == Kind::mask_to_gpr) {
        if (!read(UC_X86_REG_YMM0 + rm, rhs)) return {};
        uint64_t mask = 0;
        const unsigned step = opcode == 0xd7 ? 1 : pp ? 8 : 4;
        const auto bytes = std::bit_cast<std::array<uint8_t, 32>>(rhs);
        for (unsigned i = 0; i < length; i += step)
            mask |= uint64_t(bytes[i + step - 1] >> 7) << (i / step);
        if (!write(bases[reg], mask)) return {};
        return {next};
    }
    if (kind == Kind::to_gpr || kind == Kind::extract) {
        // VMOVD to a 32-bit register zero-extends into its 64-bit parent.
        if (!read(UC_X86_REG_XMM0 + reg, value)) return {};
        const uint64_t result = w ? std::bit_cast<std::array<uint64_t, 4>>(value)[selector & 1]
                                  : uint64_t(value[selector & 3]);
        if (direct) {
            if (!write(bases[rm], result)) return {};
            return {next};
        }
        std::memcpy(rhs.data(), &result, length);
    }
#if defined(__aarch64__) && defined(__ARM_NEON)
    // Snapshot both register inputs in one Unicorn call before writing even
    // when the destination aliases a source. Memory still uses checked reads.
    if (direct && accelerated && !shared_shift && detail::packed_binary(kind)) {
        alignas(uint64_t) Vector x{};
        const int base = wide ? UC_X86_REG_YMM0 : UC_X86_REG_XMM0;
        const int inputs[]{base + lhs, base + rm};
        void* sources[]{x.data(), rhs.data()};
        if (uc_reg_read_batch(uc, inputs, sources, 2) != UC_ERR_OK ||
            !detail::packed_neon(kind, value, x, rhs, wide) ||
            !write(UC_X86_REG_YMM0 + reg, value)) return {};
        return {next};
    }
#endif
    uint32_t half_status{}, half_flags{};
    if (to_half) {
        // VCVTPS2PH reverses ModRM operands. Convert into scratch storage
        // and defer sticky flags until the checked store succeeds.
        if (!read(UC_X86_REG_MXCSR, half_status) || !read(UC_X86_REG_YMM0 + reg, value)) return {};
        const unsigned mode = ((selector & 4) ? half_status >> 13 : selector) & 3;
        std::array<uint16_t, 16> packed{};
        for (unsigned i = 0; i < length / 2; ++i)
            packed[i] = detail::narrow_half(value[i], mode, half_status & 0x40, half_flags);
        if (half_flags & ~(half_status >> 7)) return {0, {}, "unsupported_f16c_mxcsr"};
        rhs = std::bit_cast<Vector>(packed);
        if (direct) {
            if (!write(UC_X86_REG_YMM0 + rm, rhs) ||
                (half_flags && !write(UC_X86_REG_MXCSR, half_status | half_flags))) return {};
            return {next};
        }
    }
    if (kind == Kind::extract_small) {
        Vector source{};
        if (!read(UC_X86_REG_XMM0 + (map == 1 ? rm : reg), source)) return {};
        rhs[0] = length == 1 ? std::bit_cast<std::array<uint8_t, 32>>(source)[selector & 15]
                             : std::bit_cast<std::array<uint16_t, 16>>(source)[selector & 7];
        if (direct) {
            if (!write(bases[map == 1 ? reg : rm], uint64_t(rhs[0]))) return {};
            return {next};
        }
    }
    if (kind == Kind::extract_lane128) {
        // ModRM.reg is the source. Snapshot it before an aliased XMM write;
        // rhs starts zeroed, so the upper half of the destination is cleared.
        Vector source{};
        if (!read(UC_X86_REG_YMM0 + reg, source)) return {};
        std::copy_n(source.begin() + 4 * (selector & 1), 4, rhs.begin());
        if (direct) {
            if (!write(UC_X86_REG_YMM0 + rm, rhs)) return {};
            return {next};
        }
    }
    if (direct) {
        if (kind == Kind::store) {
            if (!read((wide ? UC_X86_REG_YMM0 : UC_X86_REG_XMM0) + reg, rhs) ||
                !write(UC_X86_REG_YMM0 + rm, rhs)) return {};
            return {next};
        }
        if (kind == Kind::insert) {
            uint64_t source{};
            if (!read(bases[rm], source)) return {};
            std::memcpy(rhs.data(), &source, length);
        } else if (!fma &&
                   !read((checked_move && !wide ? UC_X86_REG_XMM0 : UC_X86_REG_YMM0) + rm, rhs)) return {};
    } else {
        uint64_t address = next;
        if (sib) {
            // SIB base 5 without a base register uses disp32, never RIP.
            // Index 4 denotes no index unless VEX.X selects r12.
            const auto base = (operand & 7) | (rm & 8);
            const auto index = ((operand >> 3) & 7) | (extended_index ? 8 : 0);
            address = 0;
            if (!no_base && !read(bases[base], address)) return {};
            if (index != 4) {
                uint64_t offset{};
                if (!read(bases[index], offset)) return {};
                address += offset << (operand >> 6);
            }
        } else if (!relative && !read(bases[rm], address)) return {};
        const auto* d = op.data() + prefix + 2 + sib;
        if (displacement == 1) address += static_cast<int8_t>(*d);
        if (displacement == 4) address += std::bit_cast<int32_t>(std::array{d[0], d[1], d[2], d[3]});
        if (aligned_move && address % length) {
            if (streaming_store)
                return {0, address, opcode == 0xe7 ? "unaligned_vmovntdq" :
                                    pp ? "unaligned_vmovntpd" : "unaligned_vmovntps"};
            if (streaming_load) return {0, address, "unaligned_vmovntdqa"};
            return {0, address, aligned_integer_move ? "unaligned_vmovdqa" : "unaligned_vmovaps"};
        }
        if (mask_move) {
            Vector mask{};
            const bool store = opcode & 2;
            const unsigned stride = (w || (opcode & 1)) ? 8 : 4;
            auto enabled = [&](unsigned offset) { return mask[(offset + stride) / 4 - 1] >> 31; };
            if (!read(UC_X86_REG_YMM0 + lhs, mask) ||
                (store && !read(UC_X86_REG_YMM0 + reg, value))) return {};
            // Never touch disabled lanes. Preflight every enabled store
            // before publishing any byte, including on write-only pages.
            auto bytes = std::span(reinterpret_cast<uint8_t*>(value.data()), length);
            for (;;) {
                for (unsigned offset = 0; offset < length; offset += stride) {
                    if (!enabled(offset)) continue;
                    const auto lane = address + offset;
                    const auto status = lane < address ? CopyResult::overflow :
                        store ? memory.probe_write(lane, stride) : memory.read(lane, bytes.subspan(offset, stride));
                    if (status != CopyResult::ok) {
                        const bool denied = status == CopyResult::protected_access;
                        return {0, lane, store ? (denied ? "write_protected" : "write_unmapped") :
                                                (denied ? "read_protected" : "read_unmapped")};
                    }
                }
                // A callback can revoke any lane or rearm an earlier one.
                if constexpr (requires { memory.publish_masked_store(address, length, stride, enabled); })
                    if (store && memory.publish_masked_store(address, length, stride, enabled)) continue;
                break;
            }
            if (store) {
                for (unsigned offset = 0; offset < length; offset += stride)
                    if (enabled(offset) && memory.write(address + offset, bytes.subspan(offset, stride)) != CopyResult::ok)
                        return {};
            } else if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
            return {next};
        }
        const unsigned start = half_store && opcode == 0x17 ? 8 : 0;
        auto data = std::span(reinterpret_cast<uint8_t*>(rhs.data()) + start, length);
        const bool store = to_half || kind == Kind::store || kind == Kind::extract_lane128 || extract_small || extract;
        if (kind == Kind::store && !read(UC_X86_REG_YMM0 + reg, rhs)) return {};
        const auto status = store ? memory.write(address, data) : memory.read(address, data);
        if (status != CopyResult::ok) {
            const bool denied = status == CopyResult::protected_access;
            // Report the first inaccessible page for split operands. VPINSRD
            // retains the original m32 address, like VMOVD.
            if (comiss || crypto || absolute || min_position || average || saturating || paired ||
                (word_product && (opcode == 0xd5 || opcode == 0xe4)) ||
                dot || addsub_ps || double_binary || fma || float_convert || double_convert ||
                (integer_fp && pp == 2) ||
                extract || align_right || (insert_integer && length != 4) || (duplicate_float && wide) ||
                mix_pd || merge_memory || half_store || scalar_divide || (blend_variable && opcode == 0x4c) ||
                unpack_q || unpack_small || unpack_high || sad_bytes || rounding || widen_scalar || square_root ||
                (reciprocal && pp == 2) || scalar_memory_move ||
                test_signs || to_half || from_half || lane_permute || permute_halves || (horizontal && pp == 3)) {
                const auto first = 4096 - address % 4096;
                if (first < length &&
                    (store ? memory.probe_write(address, first) : memory.read(address, data.first(first))) == CopyResult::ok)
                    address += first;
            }
            return {0, address, store ? (denied ? "write_protected" : "write_unmapped") :
                                        (denied ? "read_protected" : "read_unmapped")};
        }
        if (to_half && half_flags && !write(UC_X86_REG_MXCSR, half_status | half_flags)) return {};
        if (store) return {next};
    }
#if defined(__aarch64__) && defined(__ARM_FEATURE_AES)
    if (crypto) {
        Vector left{};
        if (!(imc || assist) && !read(UC_X86_REG_XMM0 + lhs, left)) return {};
        const auto result = vex128::apply(crypto_op, vreinterpretq_u8_u32(vld1q_u32(left.data())),
                                          vreinterpretq_u8_u32(vld1q_u32(rhs.data())), selector);
        vst1q_u32(value.data(), vreinterpretq_u32_u8(result));
        if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
        return {next};
    }
#endif
    if (merge_memory) {
        if (!read(UC_X86_REG_XMM0 + lhs, value)) return {};
        std::copy_n(rhs.begin(), 2, value.begin() + (opcode == 0x16 ? 2 : 0));
        if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
        return {next};
    }
    if (square_root) {
        auto apply = [&]<class Word>() -> VectorStep {
            alignas(uint64_t) std::array<Word, 32 / sizeof(Word)> result{};
            uint32_t status{};
            if (!read(UC_X86_REG_MXCSR, status)) return {};
            if (pp == 3 && !read(UC_X86_REG_XMM0 + lhs, result)) return {};
            std::memcpy(result.data(), rhs.data(), length);
            const auto original = status;
            if (!sqrt_lanes(result.data(), length / sizeof(Word), status)) return {0, {}, "unsupported_sqrt_mxcsr"};
            if (!commit_scalar(result.data(), status, original)) return {};
            return {next};
        };
        return pp ? apply.template operator()<uint64_t>() : apply.template operator()<uint32_t>();
    }
    if (widen_scalar) {
        uint32_t status{}, flags{};
        if (!read(UC_X86_REG_MXCSR, status) || !read(UC_X86_REG_XMM0 + lhs, value)) return {};
        const auto bits = detail::widen_binary32(rhs[0], status & 0x40, flags);
        if (flags & ~(status >> 7)) return {0, {}, "unsupported_cvtss2sd_mxcsr"};
        std::memcpy(value.data(), &bits, sizeof(bits));
        if (!commit_scalar(value.data(), status | flags, status)) return {};
        return {next};
    }
    if (rounding) {
        uint32_t status{}, flags{};
        if (round_scalar && !read(UC_X86_REG_XMM0 + lhs, value)) return {};
        if (!read(UC_X86_REG_MXCSR, status)) return {};
        const unsigned mode = (selector & 4) ? (status >> 13) & 3 : selector & 3;
        auto apply = [&]<class Word>() {
            auto lanes = std::bit_cast<std::array<Word, 32 / sizeof(Word)>>(value);
            std::memcpy(lanes.data(), rhs.data(), length);
            for (unsigned i = 0; i < length / sizeof(Word); ++i)
                lanes[i] = detail::round_integral(lanes[i], mode, status & 0x40, selector & 8, flags);
            return std::bit_cast<Vector>(lanes);
        };
        value = opcode & 1 ? apply.template operator()<uint64_t>() : apply.template operator()<uint32_t>();
        if (flags & ~(status >> 7)) return {0, {}, "unsupported_round_mxcsr"};
        if (!commit_scalar(value.data(), status | flags, status)) return {};
        return {next};
    }
    if (from_half) {
        if (!read(UC_X86_REG_MXCSR, half_status)) return {};
        const auto packed = std::bit_cast<std::array<uint16_t, 16>>(rhs);
        for (unsigned i = 0; i < length / 2; ++i)
            value[i] = detail::widen_half(packed[i], half_flags);
        if (half_flags & ~(half_status >> 7)) return {0, {}, "unsupported_f16c_mxcsr"};
        if (!commit_scalar(value.data(), half_status | half_flags, half_status)) return {};
        return {next};
    }
    if (integer_fp) {
        uint32_t status{};
        if (!read(UC_X86_REG_MXCSR, status)) return {};
        if ((status & ~0xe07fu) != 0x1f80)
            return {0, {}, pp == 2 ? "unsupported_vcvtss2si_mxcsr" : "unsupported_double_mxcsr"};
        const auto original = status;
        const auto bits = std::bit_cast<std::array<uint64_t, 4>>(rhs)[0];
        const uint64_t result = pp == 2 ? detail::round_binary32_to_dword(rhs[0], status) :
                                opcode == 0x2c ? truncate_binary64(bits, w, status) : round_binary64_to_dword(bits, status);
        if (!write(bases[reg], result) || (status != original && !write(UC_X86_REG_MXCSR, status))) return {};
        return {next};
    }
    if (scoped_convert) {
        uint32_t status{};
        if (!read(UC_X86_REG_XMM0 + lhs, value) || !read(UC_X86_REG_MXCSR, status)) return {};
        if ((status & ~0x807fu) != 0x1f80) return {0, {}, "unsupported_vcvtsi2ss_mxcsr"};
        const auto original = status;
        value[0] = detail::dword_to_binary32(rhs[0], status);
        if (!commit_scalar(value.data(), status, original)) return {};
        return {next};
    }
    if (permute_halves) {
        // VPERM2F128 and VPERM2I128 share bitwise routing. Each nibble
        // selects a source and half, or zeros the result via bit 3.
        // The full m256 operand is checked even when both halves are zeroed.
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        for (unsigned half = 0; half < 2; ++half) {
            const unsigned control = selector >> (4 * half);
            if (control & 8) continue;
            const auto& source = (control & 2) ? rhs : left;
            std::copy_n(source.begin() + 4 * (control & 1), 4, value.begin() + 4 * half);
        }
        if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
        return {next};
    }
    if (lane_permute) {
        Vector source{};
        if (!read(UC_X86_REG_YMM0 + lhs, source)) return {};
        // Variable VPERMILPS/PD never select across 128-bit lane boundaries.
        // Each PD control qword uses bit 1 to select an aligned pair of dwords.
        const unsigned step = opcode == 0x0c ? 1 : 2;
        for (unsigned i = 0; i < length / 4; i += step) {
            const unsigned index = (i & ~3u) | (rhs[i] & (4 - step));
            value[i] = source[index];
            if (step == 2) value[i + 1] = source[index + 1];
        }
        if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
        return {next};
    }
    if (horizontal && pp == 3) {
        Vector left{};
        uint32_t status{};
        if (!read(UC_X86_REG_YMM0 + lhs, left) || !read(UC_X86_REG_MXCSR, status)) return {};
        const auto original = status;
        if (auto reason = detail::horizontal_ps(opcode, left, rhs, value, status, accelerated, wide, scoped_vdivss))
            return {0, {}, reason};
        if (!commit_scalar(value.data(), status, original)) return {};
        return {next};
    }
    if (horizontal) {
        using Lanes = std::array<uint64_t, 4>;
        Lanes left{}, result{};
        uint32_t status{};
        if (!read(UC_X86_REG_YMM0 + lhs, left) || !read(UC_X86_REG_MXCSR, status)) return {};
        if ((status & ~(scoped_vdivss ? 0x807fu : 63u)) != 0x1f80) return {0, {}, "unsupported_double_mxcsr"};
        const auto original = status;
        const auto right = std::bit_cast<Lanes>(rhs);
        for (unsigned i = 0; i < length / 8; ++i) {
            const auto& src = (i & 1) ? right : left;
            result[i] = src[i & ~1u];
            if (auto reason = scalar_binary64(opcode == 0x7d ? 0x5c : 0x58, result[i], src[i | 1u],
                                              status, accelerated, scoped_vdivss))
                return {0, {}, reason};
        }
        if (!commit_scalar(result.data(), status, original)) return {};
        return {next};
    }
    if (test_bits) {
        Vector left{};
        uint32_t flags{};
        if (!read(UC_X86_REG_YMM0 + reg, left) || !read(UC_X86_REG_EFLAGS, flags)) return {};
        // VPTEST examines every bit. VTESTPS/PD use only each element's
        // sign bit, including for NaNs and signed zero, without touching MXCSR.
        const unsigned step = opcode == 0x0f ? 2 : 1;
        const uint32_t mask = test_signs ? 0x80000000u : UINT32_MAX;
        flags = (flags & ~0x8d5u) | 0x41u;
        for (unsigned i = step - 1; i < length / 4; i += step) {
            if (left[i] & rhs[i] & mask) flags &= ~0x40u;
            if (~left[i] & rhs[i] & mask) flags &= ~1u;
        }
        if (!write(UC_X86_REG_EFLAGS, flags)) return {};
        return {next};
    }
    if (sign_bytes) {
        alignas(uint64_t) std::array<uint8_t, 32> source{}, output{};
        if (!read(UC_X86_REG_YMM0 + lhs, source)) return {};
        const auto sign = std::bit_cast<std::array<int8_t, 32>>(rhs);
        for (unsigned i = 0; i < length; ++i)
            if (sign[i]) output[i] = sign[i] < 0 ? uint8_t(-source[i]) : source[i];
        if (!write(UC_X86_REG_YMM0 + reg, output)) return {};
        return {next};
    }
    if (reciprocal) {
        if (pp == 2 && !read(UC_X86_REG_XMM0 + lhs, value)) return {};
        for (unsigned i = 0; i < (pp == 2 ? 1 : length / 4); ++i)
            value[i] = opcode == 0x52 ? reciprocal_sqrt_estimate_bits(rhs[i]) : reciprocal_estimate_bits(rhs[i]);
        if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
        return {next};
    }
    if (comiss) {
        uint32_t status{}, flags{};
        if (!read(UC_X86_REG_XMM0 + reg, value) || !read(UC_X86_REG_MXCSR, status) ||
            !read(UC_X86_REG_EFLAGS, flags)) return {};
        if ((status & 0x1f80u) != 0x1f80u) return {0, {}, "unsupported_comiss_mxcsr"};
        const auto prior = status;
        flags = comiss_flags(value[0], rhs[0], flags, status);
        if ((prior != status && !write(UC_X86_REG_MXCSR, status)) || !write(UC_X86_REG_EFLAGS, flags))
            return {};
        return {next};
    }
    if (select_fp) {
        auto apply = [&]<class Word>() -> VectorStep {
            std::array<Word, 32 / sizeof(Word)> lanes{};
            uint32_t status{};
            if (!read((wide ? UC_X86_REG_YMM0 : UC_X86_REG_XMM0) + lhs, lanes) ||
                !read(UC_X86_REG_MXCSR, status)) return {};
            if ((status & 0x1f80u) != 0x1f80u) return {0, {}, "unsupported_scalar_minmax_mxcsr"};
            const auto prior = status;
            const auto right = std::bit_cast<decltype(lanes)>(rhs);
            select_lanes(opcode, selector, lanes.data(), right.data(), length / sizeof(Word), status);
            if (!commit_scalar(lanes.data(), status, prior)) return {};
            return {next};
        };
        return pp == 2 ? apply.template operator()<uint32_t>() : apply.template operator()<uint64_t>();
    }
    if (scalar_double) {
        std::array<uint64_t, 4> lanes{};
        uint32_t status{};
        if (!read(UC_X86_REG_XMM0 + lhs, lanes) || !read(UC_X86_REG_MXCSR, status)) return {};
        const auto original = status;
        if ((status & ~(scoped_vdivss ? 0x807fu : 63u)) != 0x1f80) return {0, {}, "unsupported_double_mxcsr"};
        const auto right = std::bit_cast<decltype(lanes)>(rhs)[0];
        if (auto reason = scalar_binary64(opcode, lanes[0], right, status, accelerated, scoped_vdivss))
            return {0, {}, reason};
        if (!commit_scalar(lanes.data(), status, original)) return {};
        return {next};
    }
    // Scalar operations merge lanes 1..3 from VEX.vvvv and clear YMMH.
    if (scalar_binary) {
        uint32_t mxcsr{};
        if (!read(UC_X86_REG_XMM0 + lhs, value) || !read(UC_X86_REG_MXCSR, mxcsr)) return {};
        const auto original = mxcsr;
        if (scalar_divide) {
            if ((mxcsr & ~0x807fu) != 0x1f80) return {0, {}, "unsupported_vdivss"};
            value[0] = detail::scoped_divide_bits(value[0], rhs[0], mxcsr);
            if (!commit_scalar(value.data(), mxcsr, original)) return {};
            return {next};
        }
        const bool modes = prepare_scoped_fp(scoped_vdivss, mxcsr, value[0], rhs[0]);
        if (modes && (mxcsr & ~63u) != 0x1f80) return {0, {}, "unsupported_scoped_ss_mxcsr"};
        if (opcode == 0x59) {
            if (!multiply_scalar(value[0], rhs[0], mxcsr, accelerated))
                return {0, {}, "unsupported_vmulss"};
        } else {
            const bool subtract = opcode == 0x5c;
            const auto flip = subtract ? 0x80000000u : 0u;
            uint32_t sum = 0x3f800000; // 1 * source +/- rhs, rounded once
            if ((mxcsr & ~63u) != 0x1f80 ||
                (!fma213_nonfinite(sum, value[0], rhs[0], mxcsr, 0u, flip) &&
                 !fused_scalar(sum, value[0], rhs[0] ^ flip, mxcsr, accelerated)))
                return {0, {}, subtract ? "unsupported_vsubss" : "unsupported_vaddss"};
            value[0] = sum;
        }
        if (modes) finish_scoped_fp(value[0], mxcsr, original);
        if (!commit_scalar(value.data(), mxcsr, original)) return {};
        return {next};
    }
    // Snapshot all three sources before writing any lane. A checked memory
    // operand supplies exactly the scalar or packed width selected above.
    if (fma) {
        auto apply = [&](auto word) -> const char* {
            using Word = decltype(word);
            alignas(uint64_t) std::array<Word, 32 / sizeof(Word)> dst{};
            alignas(uint64_t) std::array<Word, 32 / sizeof(Word)> a{}, b{};
            uint32_t mxcsr{};
            const int bank = wide ? UC_X86_REG_YMM0 : UC_X86_REG_XMM0;
            const int inputs[]{bank + reg, bank + lhs,
                               UC_X86_REG_MXCSR, bank + rm};
            void* sources[]{dst.data(), a.data(), &mxcsr, b.data()};
            // Direct reads supply an entire XMM register, including packed lanes.
            if ((wide || !try_read_scalar_regs(accelerated, uc, mxcsr, reg, dst.data(), lhs, a.data(),
                                      rm, direct ? b.data() : nullptr)) &&
                uc_reg_read_batch(uc, inputs, sources, direct ? 4 : 3) != UC_ERR_OK)
                return "fma_state_unreadable";
            if (!direct) b = std::bit_cast<decltype(b)>(rhs);
            const auto original = mxcsr;
            // Both precisions normalize DAZ inputs before NaN/invalid
            // classification, then restore prior sticky flags per lane.
            const bool modes = scoped_vdivss && (mxcsr & 0x8040u);
            if ((mxcsr & ~(modes ? 0x807fu : 63u)) != 0x1f80)
                return modes && length == 4 ? "unsupported_scoped_ss_mxcsr" : "unsupported_fma_mxcsr";
            if (!fused_lanes(opcode, dst.data(), a.data(), b.data(), length / sizeof(Word), mxcsr, accelerated, modes))
                return "fma_host_environment_failed";
            if (!commit_scalar(dst.data(), mxcsr, original))
                return "fma_state_write_failed";
            return nullptr;
        };
        if (const auto* reason = w ? apply(uint64_t{}) : apply(uint32_t{})) return {0, {}, reason};
        return {next};
    }
    if (double_convert || double_binary) {
        uint32_t status{};
        if (!read(UC_X86_REG_MXCSR, status)) return {};
        const auto original = status;
        if (widen_ps) {
            std::array<uint64_t, 4> result{};
            uint32_t flags{};
            for (unsigned i = 0; i < length / 4; ++i)
                result[i] = detail::widen_binary32(rhs[i], status & 0x40u, flags);
            if (flags & ~(status >> 7)) return {0, {}, "unsupported_double_mxcsr"};
            status |= flags;
            value = std::bit_cast<Vector>(result);
        } else if (truncate_pd) {
            if ((status & 0x1f80u) != 0x1f80u) return {0, {}, "unsupported_double_mxcsr"};
            const auto source = std::bit_cast<std::array<uint64_t, 4>>(rhs);
            for (unsigned i = 0; i < length / 8; ++i)
                value[i] = truncate_binary64(source[i], false, status);
        } else if (opcode == 0xe6) {
            // All signed 32-bit integers have exact binary64 representations.
            std::array<double, 4> result{};
            for (int i = 0; i < (wide ? 4 : 2); ++i) result[i] = std::bit_cast<int32_t>(rhs[i]);
            value = std::bit_cast<Vector>(result);
        } else {
            if ((status & ~(scoped_vdivss ? 0x807fu : 63u)) != 0x1f80) return {0, {}, "unsupported_double_mxcsr"};
            if (opcode == 0x5a) {
                auto source = std::bit_cast<std::array<uint64_t, 4>>(rhs);
                for (int i = 0; i < (wide ? 4 : 2); ++i) {
                    const auto prior = status;
                    const bool modes = prepare_scoped_fp(scoped_vdivss, status, source[i]);
                    value[i] = detail::narrow_binary64(source[i], status);
                    if (modes) finish_scoped_fp(value[i], status, prior);
                }
            } else {
                Vector left{};
                if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
                if (auto reason = packed_double(opcode, left, rhs, value, status, accelerated, wide, scoped_vdivss))
                    return {0, {}, reason};
            }
        }
        if (!commit_scalar(value.data(), status, original)) return {};
        return {next};
    }
    if (kind == Kind::float_lanes) {
        Vector left{};
        uint32_t status{};
        const int bank = wide ? UC_X86_REG_YMM0 : UC_X86_REG_XMM0;
        if ((float_binary && !read(bank + lhs, left)) || !read(UC_X86_REG_MXCSR, status)) return {};
        // Previously decoded XMM arithmetic stays with Unicorn outside the
        // correction's supported rounding, exception and denormal controls.
        if (!wide && (opcode == 0x58 || opcode == 0x59 || opcode == 0x5c) &&
            decoded_size && (status & ~63u) != 0x1f80 &&
            !(scoped_vdivss && (status & 0x8040u))) return delegate;
        const auto original = status;
        if (dot) {
            if ((status & ~(scoped_vdivss ? 0x807fu : 63u)) != 0x1f80) return {0, {}, "unsupported_packed_float_mxcsr"};
            if (!detail::dot_ps(left.data(), rhs.data(), value.data(), selector, status, accelerated, scoped_vdivss))
                return {0, {}, "packed_float_host_environment_failed"};
        } else if (auto reason = detail::packed_float(opcode, pp, selector, left, rhs, value, status, accelerated, wide, scoped_vdivss))
            return {0, {}, reason};
        if (!commit_scalar(value.data(), status, original)) return {};
        return {next};
    }
    if (shared_shift && kind != Kind::variable_qword_shift) {
        // Only the low qword of the XMM/m128 operand supplies the count.
        const auto count = uint64_t(rhs[0]) | (uint64_t(rhs[1]) << 32);
        length = wide ? 32 : 16;
        rhs.fill(count < 32 ? uint32_t(count) : 32u);
    }
    if (kind == Kind::broadcast) {
        uint32_t pattern = rhs[0];
        if (length == 1) pattern = (pattern & 0xffu) * 0x01010101u;
        if (length == 2) pattern = (pattern & 0xffffu) * 0x00010001u;
        std::fill_n(value.begin(), wide ? 8 : 4, pattern);
    } else if (kind == Kind::broadcast_lane) {
        std::copy_n(rhs.begin(), 4, value.begin());
        std::copy_n(rhs.begin(), 4, value.begin() + 4);
    } else if (kind == Kind::widen) {
        auto extend = [&]<class In, class Out>() {
            const auto input = std::bit_cast<std::array<In, 32 / sizeof(In)>>(rhs);
            std::array<Out, 32 / sizeof(Out)> result{};
            for (unsigned i = 0; i < length / sizeof(In); ++i)
                result[i] = static_cast<Out>(input[i]);
            return std::bit_cast<Vector>(result);
        };
        switch (opcode) {
        case 0x20: value = extend.template operator()<int8_t, int16_t>(); break;
        case 0x21: value = extend.template operator()<int8_t, int32_t>(); break;
        case 0x22: value = extend.template operator()<int8_t, int64_t>(); break;
        case 0x23: value = extend.template operator()<int16_t, int32_t>(); break;
        case 0x24: value = extend.template operator()<int16_t, int64_t>(); break;
        case 0x25: value = extend.template operator()<int32_t, int64_t>(); break;
        case 0x30: value = extend.template operator()<uint8_t, uint16_t>(); break;
        case 0x31: value = extend.template operator()<uint8_t, uint32_t>(); break;
        case 0x32: value = extend.template operator()<uint8_t, uint64_t>(); break;
        case 0x33: value = extend.template operator()<uint16_t, uint32_t>(); break;
        case 0x34: value = extend.template operator()<uint16_t, uint64_t>(); break;
        case 0x35: value = extend.template operator()<uint32_t, uint64_t>(); break;
        default: return {};
        }
    } else if (absolute) {
        auto magnitudes = [&]<class T>() {
            using Lanes = std::array<T, 32 / sizeof(T)>;
            const auto input = std::bit_cast<Lanes>(rhs);
            Lanes result{};
            // Unsigned negation also handles the most negative signed input.
            for (unsigned i = 0; i < length / sizeof(T); ++i)
                result[i] = input[i] >> (8 * sizeof(T) - 1) ? T(0 - input[i]) : input[i];
            return std::bit_cast<Vector>(result);
        };
        if (opcode == 0x1c) value = magnitudes.template operator()<uint8_t>();
        else if (opcode == 0x1d) value = magnitudes.template operator()<uint16_t>();
        else value = magnitudes.template operator()<uint32_t>();
    } else if (min_position) {
        const auto words = std::bit_cast<std::array<uint16_t, 16>>(rhs);
        const auto first = std::min_element(words.begin(), words.begin() + 8);
        value[0] = *first | (uint32_t(first - words.begin()) << 16);
    } else if (kind == Kind::minmax) {
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        // Bit 2 selects the maximum in both the 0F and 0F38 maps.
        auto select = [&]<class T>() {
            using Lanes = std::array<T, 32 / sizeof(T)>;
            const auto a = std::bit_cast<Lanes>(left);
            const auto b = std::bit_cast<Lanes>(rhs);
            Lanes result{};
            for (unsigned i = 0; i < length / sizeof(T); ++i)
                result[i] = (opcode & 4) ? std::max(a[i], b[i]) : std::min(a[i], b[i]);
            return std::bit_cast<Vector>(result);
        };
        switch (opcode & ~4u) {
        case 0xda: value = select.template operator()<uint8_t>(); break;
        case 0xea: value = select.template operator()<int16_t>(); break;
        case 0x38: value = select.template operator()<int8_t>(); break;
        case 0x39: value = select.template operator()<int32_t>(); break;
        case 0x3a: value = select.template operator()<uint16_t>(); break;
        default: return {};
        }
    } else if (paired) {
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        if (opcode == 0x04) {
            // VPMADDUBSW saturates the pair sum, after multiplying
            // unsigned bytes from the left by signed bytes from the right.
            const auto a = std::bit_cast<std::array<uint8_t, 32>>(left);
            const auto b = std::bit_cast<std::array<int8_t, 32>>(rhs);
            std::array<int16_t, 16> out{};
            for (unsigned i = 0; i < length; i += 2) {
                const int sum = a[i] * b[i] + a[i + 1] * b[i + 1];
                out[i / 2] = int16_t(std::clamp(sum, -32768, 32767));
            }
            value = std::bit_cast<Vector>(out);
        } else {
            // VPHADDW and VPHSUBD wrap within each 128-bit half. Each
            // source supplies half of the output elements in that lane.
            auto pairs = [&]<class Word>() {
                constexpr unsigned n = 16 / sizeof(Word);
                using Lanes = std::array<Word, 2 * n>;
                const auto a = std::bit_cast<Lanes>(left), b = std::bit_cast<Lanes>(rhs);
                Lanes out{};
                for (unsigned lane = 0; lane < length / sizeof(Word); lane += n) {
                    for (unsigned i = 0; i < n; ++i) {
                        const auto& src = i < n / 2 ? a : b;
                        const auto j = lane + 2 * (i % (n / 2));
                        if constexpr (sizeof(Word) == 2) out[lane + i] = Word(src[j] + src[j + 1]);
                        else out[lane + i] = src[j] - src[j + 1];
                    }
                }
                return std::bit_cast<Vector>(out);
            };
            value = opcode == 0x01 ? pairs.template operator()<uint16_t>() : pairs.template operator()<uint32_t>();
        }
    } else if (kind == Kind::word_product) {
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        using Words = std::array<int16_t, 16>;
        const auto a = std::bit_cast<Words>(left), b = std::bit_cast<Words>(rhs);
        for (unsigned i = 0; i < length / 2; ++i) {
            const auto product = opcode == 0xe4 ? uint32_t(uint16_t(a[i])) * uint16_t(b[i])
                                                : uint32_t(int32_t(a[i]) * b[i]);
            // PMADDWD wraps when both products are 0x40000000.
            if (opcode == 0xf5) value[i / 2] += product;
            else {
                const auto half = opcode == 0xd5 ? product & 0xffffu : product >> 16;
                value[i / 2] |= half << (16 * (i & 1));
            }
        }
    } else if (kind == Kind::multiply_low || kind == Kind::horizontal_add) {
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        if (kind == Kind::multiply_low) {
            // VPMULLD keeps the low 32 bits, independent of signedness.
            for (unsigned i = 0; i < length / 4; ++i) value[i] = left[i] * rhs[i];
        } else {
            // VPHADDD sums adjacent pairs independently in each 128-bit lane.
            for (unsigned i = 0; i < length / 4; i += 4) {
                value[i] = left[i] + left[i + 1];
                value[i + 1] = left[i + 2] + left[i + 3];
                value[i + 2] = rhs[i] + rhs[i + 1];
                value[i + 3] = rhs[i + 2] + rhs[i + 3];
            }
        }
    } else if (kind == Kind::multiply_even) {
        // VPMULDQ and VPMULUDQ widen only the even dwords. Sign-extend
        // before multiplication so even INT32_MIN squared fits exactly.
        alignas(uint64_t) Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        std::array<uint64_t, 4> products{};
        for (unsigned i = 0; i < length / 8; ++i) {
            const auto a = left[2 * i], b = rhs[2 * i];
            if (opcode == 0x28)
                products[i] = uint64_t(int64_t(std::bit_cast<int32_t>(a)) * std::bit_cast<int32_t>(b));
            else products[i] = uint64_t(a) * b;
        }
        value = std::bit_cast<Vector>(products);
    } else if (average || saturating || (wrapping && kind != Kind::add && kind != Kind::subtract)) {
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        // Unsigned narrowing confines wraparound to the active element width.
        auto calculate = [&]<class T>() {
            using Lanes = std::array<T, 32 / sizeof(T)>;
            const auto a = std::bit_cast<Lanes>(left);
            const auto b = std::bit_cast<Lanes>(rhs);
            Lanes result{};
            const bool subtract = opcode >= 0xf8 && opcode <= 0xfb;
            for (unsigned i = 0; i < length / sizeof(T); ++i) {
                if (average) result[i] = (a[i] + b[i] + 1) >> 1;
                else if (opcode == 0xdc) result[i] = std::min<unsigned>(a[i] + b[i], 255);
                else if (saturating) result[i] = a[i] < b[i] ? 0 : a[i] - b[i];
                else result[i] = static_cast<T>(subtract ? a[i] - b[i] : a[i] + b[i]);
            }
            return std::bit_cast<Vector>(result);
        };
        if (kind == Kind::add_bytes || kind == Kind::subtract_bytes || opcode == 0xe0 ||
            opcode == 0xd8 || opcode == 0xdc)
            value = calculate.template operator()<uint8_t>();
        else if (kind == Kind::add_words || kind == Kind::subtract_words || opcode == 0xe3 || opcode == 0xd9)
            value = calculate.template operator()<uint16_t>();
        else value = calculate.template operator()<uint64_t>();
    } else if (kind == Kind::permute_qwords) {
        const auto src = std::bit_cast<std::array<uint64_t, 4>>(rhs);
        std::array<uint64_t, 4> out;
        for (unsigned i = 0; i < 4; ++i) out[i] = src[(selector >> (2 * i)) & 3];
        value = std::bit_cast<Vector>(out);
    } else if (align_right) {
        // Concatenate r/m below VEX.vvvv independently per 128-bit lane.
        // Even an overshift requires the full memory operand.
        if (selector < 32) {
            Vector left{};
            if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
            for (unsigned lane = 0; lane < length / 4; lane += 4) {
                uint8_t pair[48]{};
                std::memcpy(pair, rhs.data() + lane, 16);
                std::memcpy(pair + 16, left.data() + lane, 16);
                std::memcpy(value.data() + lane, pair + selector, 16);
            }
        }
    } else if (byte_shift) {
        using Bytes = std::array<uint8_t, 32>;
        const auto input = std::bit_cast<Bytes>(rhs);
        Bytes output{};
        const auto n = std::min(selector, 16u);
        const bool left = (reg & 7) == 7;
        for (unsigned i = 0; i < length; i += 16)
            std::copy_n(input.begin() + i + (left ? 0 : n), 16 - n, output.begin() + i + (left ? n : 0));
        value = std::bit_cast<Vector>(output);
    } else if (kind == Kind::variable_qword_shift || (kind == Kind::shift_words && opcode == 0x73)) {
        // Immediate shifts take data from r/m. Shared counts always
        // come from qword zero of XMM/m128, even for a YMM result.
        const bool left = immediate ? (reg & 7) == 6 : opcode == 0x47 || opcode == 0xf3;
        using Qwords = std::array<uint64_t, 4>;
        const auto operand = std::bit_cast<Qwords>(rhs);
        auto source = operand;
        if (!immediate && !read(UC_X86_REG_YMM0 + lhs, source)) return {};
        Qwords result{};
        for (unsigned i = 0; i < (wide ? 4 : 2); ++i) {
            const auto count = immediate ? selector : operand[shared_shift ? 0 : i];
            if (count < 64) result[i] = left ? source[i] << count : source[i] >> count;
        }
        value = std::bit_cast<Vector>(result);
    } else if (kind == Kind::arithmetic_dword_shift ||
               (kind == Kind::shift_words && opcode == 0x72 && (reg & 7) == 4)) {
        // VPSRAVD/VPSRAD replicate the sign for counts at or above 32.
        const bool variable = kind == Kind::arithmetic_dword_shift;
        auto source = rhs;
        if (variable && !read(UC_X86_REG_YMM0 + lhs, source)) return {};
        for (unsigned i = 0; i < length / 4; ++i) {
            const auto count = variable ? rhs[i] : selector;
            value[i] = uint32_t(std::bit_cast<int32_t>(source[i]) >> std::min(count, 31u));
        }
    } else if (kind == Kind::shift_words && opcode == 0x72) {
        for (unsigned i = 0; i < length / 4; ++i)
            value[i] = selector >= 32 ? 0 : (reg & 7) == 6 ? rhs[i] << selector : rhs[i] >> selector;
    } else if (kind == Kind::shift_words || kind == Kind::shared_word_shift) {
        const unsigned count = shared_shift ? rhs[0] : selector;
        const bool arithmetic = shared_shift ? opcode == 0xe1 : (reg & 7) == 4;
        const bool right = shared_shift ? opcode == 0xd1 : (reg & 7) == 2;
        if (shared_shift && !read(UC_X86_REG_YMM0 + lhs, rhs)) return {};
        auto words = std::bit_cast<std::array<uint16_t, 16>>(rhs);
        for (auto& word : words) {
            if (arithmetic) {
                // VPSRAW saturates the count and replicates the sign bit.
                word = uint16_t(std::bit_cast<int16_t>(word) >> std::min(count, 15u));
            } else if (count >= 16) word = 0;
            else if (right) word >>= count;
            else word = uint16_t(uint32_t(word) << count);
        }
        value = std::bit_cast<Vector>(words);
        if (!wide) std::fill(value.begin() + 4, value.end(), 0);
    } else if (kind == Kind::pack_dwords || kind == Kind::pack_words ||
               kind == Kind::pack_unsigned_bytes || kind == Kind::pack_unsigned_words) {
        Vector x{};
        if (!read(UC_X86_REG_YMM0 + lhs, x)) return {};
        // Each 128-bit lane packs its own left half then right half.
        auto pack = [&]<class In, class Out>() {
            constexpr unsigned n = 16 / sizeof(In);
            const auto a = std::bit_cast<std::array<In, 2 * n>>(x);
            const auto b = std::bit_cast<std::array<In, 2 * n>>(rhs);
            std::array<Out, 4 * n> out{};
            auto narrow = [](In v) {
                return static_cast<Out>(std::clamp<In>(v, std::numeric_limits<Out>::min(),
                                                        std::numeric_limits<Out>::max()));
            };
            for (unsigned lane = 0; lane < length / 16; ++lane)
                for (unsigned i = 0; i < n; ++i) {
                    out[2 * lane * n + i] = narrow(a[lane * n + i]);
                    out[2 * lane * n + n + i] = narrow(b[lane * n + i]);
                }
            return std::bit_cast<Vector>(out);
        };
        if (kind == Kind::pack_dwords) value = pack.template operator()<int32_t, int16_t>();
        else if (kind == Kind::pack_unsigned_words) value = pack.template operator()<int32_t, uint16_t>();
        else if (kind == Kind::pack_unsigned_bytes) value = pack.template operator()<int16_t, uint8_t>();
        else value = pack.template operator()<int16_t, int8_t>();
    } else if (kind == Kind::blend && opcode == 0x4c) {
        // The mask register (imm8[7:4]) may alias either input or destination.
        using Bytes = std::array<uint8_t, 32>;
        alignas(uint64_t) Bytes bytes{}, mask{};
        const auto bank = wide ? UC_X86_REG_YMM0 : UC_X86_REG_XMM0;
        if (!read(bank + lhs, bytes) || !read(bank + (selector >> 4), mask)) return {};
        const auto right = std::bit_cast<Bytes>(rhs);
        for (unsigned i = 0; i < length; ++i)
            if (mask[i] & 0x80) bytes[i] = right[i];
        value = std::bit_cast<Vector>(bytes);
    } else if (kind == Kind::blend) {
        // imm8[7:4] names the mask, which may alias the destination.
        // VBLENDVPS selects dwords by bit 31, VBLENDVPD qwords by bit 63.
        alignas(uint64_t) Vector mask{};
        const auto bank = wide ? UC_X86_REG_YMM0 : UC_X86_REG_XMM0;
        if (!read(bank + (selector >> 4), mask) || !read(bank + lhs, value)) return {};
        const unsigned words = opcode == 0x4b ? 2 : 1;
        for (unsigned i = 0; i < length / sizeof(uint32_t); i += words)
            if (mask[i + words - 1] >> 31) std::copy_n(rhs.begin() + i, words, value.begin() + i);
    } else if (permute32) {
        // VPERMPS/VPERMD select raw dwords across the entire YMM. Both
        // operands may alias the destination, including the index register.
        alignas(uint64_t) Vector indices{};
        if (!read(UC_X86_REG_YMM0 + lhs, indices)) return {};
        for (size_t i = 0; i < value.size(); ++i) value[i] = rhs[indices[i] & 7];
    } else if (kind == Kind::shuffle_bytes) {
        alignas(uint64_t) std::array<uint8_t, 32> source{}, shuffled{};
        if (!read(UC_X86_REG_YMM0 + lhs, source)) return {};
        auto indices = std::bit_cast<std::array<uint8_t, 32>>(rhs);
        for (unsigned i = 0; i < length; ++i)
            if (!(indices[i] & 0x80)) shuffled[i] = source[(i & 16) | (indices[i] & 15)];
        value = std::bit_cast<Vector>(shuffled);
    } else if (kind == Kind::broadcast_qword) {
        for (unsigned i = 0; i < (wide ? 8u : 4u); ++i) value[i] = rhs[i % 2];
    } else if (kind == Kind::unpack_qword) {
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        // Both PD and QDQ select the same half in each independent 128-bit lane.
        const unsigned offset = (opcode & 1) * 2;
        for (unsigned lane = 0; lane < length / 4; lane += 4) {
            std::copy_n(left.begin() + lane + offset, 2, value.begin() + lane);
            std::copy_n(rhs.begin() + lane + offset, 2, value.begin() + lane + 2);
        }
    } else if (kind == Kind::shuffle_pairs) {
        // VSHUFPD selects even outputs from VEX.vvvv and odd outputs from
        // ModRM. VPERMILPD uses ModRM throughout. One bit per output qword.
        Vector left{};
        if (mix_pd && !read(UC_X86_REG_YMM0 + lhs, left)) return {};
        for (unsigned pair = 0; pair < length / 8; ++pair) {
            const auto& input = mix_pd && !(pair & 1) ? left : rhs;
            const auto src = (pair & ~1u) | ((selector >> pair) & 1);
            std::copy_n(input.begin() + 2 * src, 2, value.begin() + 2 * pair);
        }
    } else if (kind == Kind::insert_half) {
        if (!read(UC_X86_REG_YMM0 + lhs, value)) return {};
        std::copy_n(rhs.begin(), 4, value.begin() + 4 * (selector & 1));
    } else if (kind == Kind::insert) {
        if (!read(UC_X86_REG_XMM0 + lhs, value)) return {};
        const auto offset = length * (selector & (16 / length - 1));
        std::memcpy(reinterpret_cast<uint8_t*>(value.data()) + offset, rhs.data(), length);
    } else if (kind == Kind::insert_word) {
        if (!read(UC_X86_REG_XMM0 + lhs, value)) return {};
        value[(selector >> 4) & 3] = rhs[direct ? selector >> 6 : 0];
        for (unsigned i = 0; i < 4; ++i)
            if (selector & (1u << i)) value[i] = 0;
    } else if (kind == Kind::mix) {
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        for (unsigned lane = 0; lane < length / 4; lane += 4)
            for (unsigned i = 0; i < 4; ++i)
                value[lane + i] = (i < 2 ? left : rhs)[lane + ((selector >> (2 * i)) & 3)];
    } else if (kind == Kind::duplicate_float) {
        if (pp == 3) {
            // Duplicate the low qword of each 128-bit lane independently.
            for (unsigned lane = 0; lane < (wide ? 8u : 4u); lane += 4) {
                value[lane] = value[lane + 2] = rhs[lane];
                value[lane + 1] = value[lane + 3] = rhs[lane + 1];
            }
        } else {
            // VMOVSLDUP repeats even dwords, VMOVSHDUP repeats odd dwords.
            const unsigned select = opcode == 0x16 ? 1 : 0;
            for (unsigned i = 0; i < length / 4; ++i) value[i] = rhs[(i & ~1u) | select];
        }
    } else if (kind == Kind::blend_immediate) {
        Vector left{};
        if (!read(UC_X86_REG_YMM0 + lhs, left)) return {};
        if (opcode == 0x0e) {
            using Words = std::array<uint16_t, 16>;
            const auto a = std::bit_cast<Words>(left), b = std::bit_cast<Words>(rhs);
            Words result{};
            for (unsigned i = 0; i < length / 2; ++i)
                result[i] = selector & (1u << (i & 7)) ? b[i] : a[i];
            value = std::bit_cast<Vector>(result);
        } else {
            for (unsigned i = 0; i < length / 4; ++i)
                value[i] = (selector & (1u << (opcode == 0x0d ? i / 2 : i))) ? rhs[i] : left[i];
        }
    } else if (packed_shuffle && pp >= 2) {
        // VPSHUFHW/LW reorder one half of each lane and copy the other half unchanged.
        const auto words = std::bit_cast<std::array<uint16_t, 16>>(rhs);
        std::array<uint16_t, 16> result{};
        const unsigned half = pp == 2 ? 4 : 0;
        for (unsigned lane = 0; lane < length / 2; lane += 8) {
            std::copy_n(words.begin() + lane, 8, result.begin() + lane);
            for (unsigned i = 0; i < 4; ++i)
                result[lane + half + i] = words[lane + half + ((selector >> (i * 2)) & 3)];
        }
        value = std::bit_cast<Vector>(result);
    } else if (kind == Kind::shuffle) {
        for (unsigned lane = 0; lane < length / 4; lane += 4)
            for (unsigned i = 0; i < 4; ++i)
                value[lane + i] = rhs[lane + ((selector >> (i * 2)) & 3)];
    } else if (kind == Kind::load) value = rhs;
    else {
        Vector x{};
        if (!read(UC_X86_REG_YMM0 + lhs, x)) return {};
#if defined(__aarch64__) && defined(__ARM_NEON)
        if (accelerated && detail::packed_neon(kind, value, x, rhs, wide)) {
            if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
            return {next};
        }
#endif
        if (integer_equal || integer_greater) {
            // One all-bits mask per signed lane. Inactive VEX.128 lanes stay clear.
            auto compare = [&]<class T>() {
                using Lanes = std::array<T, 32 / sizeof(T)>;
                const auto a = std::bit_cast<Lanes>(x), b = std::bit_cast<Lanes>(rhs);
                Lanes result{};
                for (unsigned i = 0; i < length / sizeof(T); ++i)
                    result[i] = (integer_equal ? a[i] == b[i] : a[i] > b[i]) ? -1 : 0;
                return std::bit_cast<Vector>(result);
            };
            switch (opcode) {
            case 0x64: case 0x74: value = compare.template operator()<int8_t>(); break;
            case 0x65: case 0x75: value = compare.template operator()<int16_t>(); break;
            case 0x66: case 0x76: value = compare.template operator()<int32_t>(); break;
            default: value = compare.template operator()<int64_t>(); break;
            }
            if (!write(UC_X86_REG_YMM0 + reg, value)) return {};
            return {next};
        }
        for (unsigned i = 0; i < length / 4; ++i) {
            switch (kind) {
            case Kind::unpack_low_bytes:
            case Kind::unpack_high_bytes:
            case Kind::unpack_low_words:
            case Kind::unpack_high_words: {
                // Each output dword interleaves one 16-bit slice from each input.
                const unsigned src = (i & ~3u) + ((opcode & 8) ? 2 : 0) + (i % 4) / 2;
                const unsigned shift = (i & 1) * 16;
                const auto a = (x[src] >> shift) & 0xffffu, b = (rhs[src] >> shift) & 0xffffu;
                value[i] = opcode & 1 ? a | (b << 16) :
                    (a & 255) | ((b & 255) << 8) | ((a & 0xff00) << 8) | ((b & 0xff00) << 16);
                break;
            }
            case Kind::unpack_low:
            case Kind::unpack_high:
                value[i] = (i & 1 ? rhs : x)[(i & ~3u) + (unpack_high ? 2 : 0) + (i % 4) / 2];
                break;
            case Kind::sad_bytes:
                // One unsigned sum per eight bytes. The remaining bits
                // of each qword and any inactive upper lane stay zero.
                for (unsigned shift = 0; shift < 32; shift += 8) {
                    const auto a = (x[i] >> shift) & 255, b = (rhs[i] >> shift) & 255;
                    value[i & ~1u] += a > b ? a-b : b-a;
                }
                break;
            case Kind::xor_bits: value[i] = x[i] ^ rhs[i]; break;
            case Kind::add: value[i] = x[i] + rhs[i]; break;
            case Kind::minimum: value[i] = std::min(x[i], rhs[i]); break;
            case Kind::maximum: value[i] = std::max(x[i], rhs[i]); break;
            case Kind::shift_right: value[i] = rhs[i] >= 32 ? 0 : x[i] >> rhs[i]; break;
            case Kind::shift_left: value[i] = rhs[i] >= 32 ? 0 : x[i] << rhs[i]; break;
            case Kind::subtract: value[i] = x[i] - rhs[i]; break;
            case Kind::bit_or: value[i] = x[i] | rhs[i]; break;
            case Kind::bit_and: value[i] = x[i] & rhs[i]; break;
            case Kind::and_not: value[i] = ~x[i] & rhs[i]; break;
            default: return {};
            }
        }
    }
    const int destination = kind == Kind::shift_words ? lhs : reg;
    if (!write(UC_X86_REG_YMM0 + destination, value)) return {};
    return {next};
}
}
