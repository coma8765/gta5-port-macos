#pragma once
#include "vector.hpp"
#include "fex_operand.hpp"
#include <bit>
#include <cstring>
#if defined(__APPLE__) && defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace ps5::cpu {
// Floating-point operations run on the resident split-AVX frame. The caller clears
// YMMH only on success. A decline leaves both the frame and MXCSR untouched.
struct FexFloat {
    unsigned length{}, dest{};
    uint16_t inputs{};
    unsigned lhs{}, rhs{}, opcode{};
    bool fp64{}, packed{};

    // Like VSUBSS, the reference can use destructive SSE semantics. Only
    // commit if every lane agrees and the guest exception flags cannot change.
    bool packed_memory(uint64_t (*xmm)[2], const uint8_t* host, uint32_t mxcsr) const {
#if defined(__APPLE__) && defined(__aarch64__)
        auto& dst = xmm[dest];
        if (lhs != dest && (dst[0] != xmm[lhs][0] || dst[1] != xmm[lhs][1])) return false;
        auto unusual = [](uint32x4_t bits) {
            auto mag = vandq_u32(bits, vdupq_n_u32(0x7fffffff));
            // Subtracting one wraps both signed zeros out of the subnormal range.
            return vorrq_u32(vcltq_u32(vsubq_u32(mag, vdupq_n_u32(1)), vdupq_n_u32(0x007fffff)),
                             vcgeq_u32(mag, vdupq_n_u32(0x7f800000)));
        };
        uint32x4_t a, b, result;
        std::memcpy(&a, dst, sizeof(a));
        // Preserve guest load ordering, including unaligned m128 operands.
        asm volatile("ldr %q0, [%1]\n\tdmb ishld" : "=w"(b) : "r"(host) : "memory");
        if (vmaxvq_u32(vorrq_u32(unusual(a), unusual(b)))) return false;
        uint64_t control, saved, flags;
        asm volatile("mrs %0, fpcr" : "=r"(control));
        if (control) return false;
        if (opcode == 0x58) {
            asm volatile("mrs %0, fpsr\n\tmsr fpsr, xzr\n\t"
                         "fadd %2.4s, %3.4s, %4.4s\n\t"
                         "mrs %1, fpsr\n\tmsr fpsr, %0"
                         : "=&r"(saved), "=r"(flags), "=w"(result)
                         : "w"(a), "w"(b) : "memory");
        } else {
            asm volatile("mrs %0, fpsr\n\tmsr fpsr, xzr\n\t"
                         "fmul %2.4s, %3.4s, %4.4s\n\t"
                         "mrs %1, fpsr\n\tmsr fpsr, %0"
                         : "=&r"(saved), "=r"(flags), "=w"(result)
                         : "w"(a), "w"(b) : "memory");
        }
        // Only IXC is safe when guest PE is already sticky. Exact
        // subnormal results need a separate check even with a clear FPSR.
        if ((flags & ~16ULL) || ((flags & 16) && !(mxcsr & 32)) ||
            vmaxvq_u32(unusual(result))) return false;
        std::memcpy(dst, &result, sizeof(result));
        return true;
#else
        return false;
#endif
    }

    // VCVTSI2SS is decoded as destructive SSE in the reference. Only
    // convert when the VEX merge lanes agree and no precision flag can
    // change. The caller independently checks YMMH and MXCSR.
    bool convert_i32(uint64_t (*xmm)[2], uint32_t word) const {
        auto& dst = xmm[dest];
        if (lhs != dest && (((dst[0] ^ xmm[lhs][0]) >> 32) || dst[1] != xmm[lhs][1]))
            return false;
        const auto value = std::bit_cast<int32_t>(word);
        const uint32_t magnitude = value < 0 ? 0u - word : word;
        if (magnitude > (1u << 24) &&
            std::bit_width(magnitude) > 24 + std::countr_zero(magnitude)) return false;
        const auto bits = std::bit_cast<uint32_t>(static_cast<float>(value));
        dst[0] = (dst[0] & 0xffffffff00000000ULL) | bits;
        return true;
    }

    // The reference handles VSUBSS as SSE SUBSS. Its first operand and
    // merge lanes come from the destination and its high YMM half survives.
    // The dispatcher checks zero YMMH and default masked MXCSR before entry.
    // Admit only equivalent operands and effects, including sticky precision.
    bool subtract(uint64_t (*xmm)[2], uint32_t word, uint32_t mxcsr) const {
#if defined(__APPLE__) && defined(__aarch64__)
        auto& dst = xmm[dest];
        if (lhs != dest && (dst[0] != xmm[lhs][0] || dst[1] != xmm[lhs][1])) return false;
        auto ordinary = [](uint32_t bits) {
            const unsigned exponent = (bits >> 23) & 255;
            return !(bits << 1) || (exponent && exponent != 255);
        };
        const uint32_t left = dst[0];
        if (!ordinary(left) || !ordinary(word)) return false;
        uint64_t control, saved, flags;
        asm volatile("mrs %0, fpcr" : "=r"(control));
        if (control) return false;
        float result;
        asm volatile("mrs %0, fpsr\n\t"
                     "msr fpsr, xzr\n\t"
                     "fsub %s2, %s3, %s4\n\t"
                     "mrs %1, fpsr\n\t"
                     "msr fpsr, %0"
                     : "=&r"(saved), "=r"(flags), "=w"(result)
                     : "w"(std::bit_cast<float>(left)), "w"(std::bit_cast<float>(word))
                     : "memory");
        const auto bits = std::bit_cast<uint32_t>(result);
        if (!ordinary(bits) || ((flags & 16) && !(mxcsr & 32))) return false;
        dst[0] = (dst[0] & 0xffffffff00000000ULL) | bits;
        return true;
#else
        return false;
#endif
    }

    bool execute(uint64_t (*xmm)[2], uint32_t& mxcsr, const uint64_t* loaded = nullptr) const {
        if (!length || (mxcsr & ~63u) != 0x1f80) return false;
        uint32_t status = mxcsr;
        const unsigned merge = opcode >= 0xa9 ? dest : lhs;
        auto apply = [&](auto low) {
            using Word = decltype(low);
            const Word a = xmm[lhs][0], b = loaded ? *loaded : xmm[rhs][0];
            constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
            if (opcode == 0x5e) return divide(xmm, status, a, b);
            if (opcode == 0x59) {
                // Match vector_step's operand order. The finite probe can
                // raise DE for the first operand before finding a NaN in
                // the second. The exceptional path must retain that flag.
                const Word zero = (a ^ b) & sign;
                low = a;
                if (!fused_scalar(low, b, zero, status, true)) {
                    low = b;
                    if (!fma213_nonfinite(low, a, zero, status, Word{}, Word{})) return false;
                }
            } else {
                // VADDSS uses 1 * a + b. Only the FMA variants flip signs.
                const Word flip_product = opcode != 0x58 && (opcode & 4) ? sign : 0;
                const Word flip_sum = opcode != 0x58 && (opcode & 2) ? sign : 0;
                if (opcode == 0x58) low = 0x3f800000;
                if (!fma213_nonfinite(low, a, b, status, flip_product, flip_sum)) {
                    low ^= flip_product;
                    if (!fused_scalar(low, a, b ^ flip_sum, status, true)) return false;
                }
            }
            if constexpr (sizeof(Word) == 8) xmm[dest][0] = low;
            else xmm[dest][0] = (xmm[merge][0] & 0xffffffff00000000ULL) | low;
            xmm[dest][1] = xmm[merge][1];
            return true;
        };
        if (!(fp64 ? apply(xmm[dest][0]) : apply(uint32_t(opcode >= 0xa9 ? xmm[dest][0] : 0))))
            return false;
        mxcsr = status;
        return true;
    }

private:
    bool divide(uint64_t (*xmm)[2], uint32_t& status, uint32_t a, uint32_t b) const {
#if defined(__APPLE__) && defined(__aarch64__)
        // Match correct_scalar's ordinary-input path. Leave exceptional and
        // gradual underflow cases to the compatibility engine.
        auto normal = [](uint32_t bits) {
            const auto exponent = (bits >> 23) & 255u;
            return exponent && exponent != 255;
        };
        if (((a << 1) && !normal(a)) || !normal(b)) return false;
        uint64_t control, saved, flags;
        asm volatile("mrs %0, fpcr" : "=r"(control));
        if (control) return false;
        float result;
        asm volatile("mrs %0, fpsr\n\t"
                     "msr fpsr, xzr\n\t"
                     "fdiv %s2, %s3, %s4\n\t"
                     "mrs %1, fpsr\n\t"
                     "msr fpsr, %0"
                     : "=&r"(saved), "=r"(flags), "=w"(result)
                     : "w"(std::bit_cast<float>(a)), "w"(std::bit_cast<float>(b))
                     : "memory");
        const auto bits = std::bit_cast<uint32_t>(result);
        if ((a << 1) && !normal(bits)) return false;
        if (flags & 16) status |= 32;
        xmm[dest][0] = (xmm[lhs][0] & 0xffffffff00000000ULL) | bits;
        xmm[dest][1] = xmm[lhs][1];
        return true;
#else
        return false;
#endif
    }
};

inline FexFloat decode_float(std::span<const uint8_t> bytes) {
    if (bytes.size() < 4) return {};
    const bool fma = bytes[0] == 0xc4;
    if (fma) {
        if (bytes.size() < 5 || (bytes[1] & 31) != 2 || (bytes[2] & 7) != 1 ||
            (bytes[3] & 0xf9) != 0xa9) return {};
    } else if (bytes[0] != 0xc5 || (bytes[1] & 7) != 2 ||
               (bytes[2] != 0x58 && bytes[2] != 0x59 && bytes[2] != 0x5e)) return {};
    const unsigned n = fma ? 5 : 4;
    const unsigned modrm = bytes[n - 1];
    if (modrm < 0xc0) return {};
    const unsigned dest = ((modrm >> 3) & 7) | ((~bytes[1] & 128) >> 4);
    const unsigned lhs = (~bytes[n - 3] & 120) >> 3;
    const unsigned rhs = (modrm & 7) | (fma ? ((~bytes[1] & 32) >> 2) : 0);
    // The reference handles destructive divides through its SSE path,
    // which can retain high YMM lanes. Keep that case on the same path.
    if (!fma && bytes[2] == 0x5e && dest == lhs) return {};
    const auto inputs = (1u << lhs) | (1u << rhs) | (fma ? 1u << dest : 0u);
    return {n, dest, uint16_t(inputs), lhs, rhs, bytes[n - 2], fma && (bytes[2] & 128)};
}

// Keep legacy SSE compatibility checks separate from folded VMOV pairs.
inline FexFloat decode_legacy_float(std::span<const uint8_t> bytes, FexOperand& access) {
    if (bytes.size() < 4) return {};
    const bool c4 = bytes[0] == 0xc4;
    const unsigned i = c4 ? 4 : 3;
    if (c4 ? (bytes.size() <= i || (bytes[1] & 31) != 1 || (bytes[2] & 128))
           : bytes[0] != 0xc5) return {};
    const auto op = bytes[i - 1];
    const bool packed = (op == 0x58 || op == 0x59) && (bytes[i - 2] & 7) == 0 && bytes[i] < 0xc0;
    if (!packed && ((op != 0x5c && op != 0x2a) || (bytes[i - 2] & 7) != 2)) return {};
    const unsigned rex = (~bytes[1] >> 5) & (c4 ? 7 : 4);
    const unsigned dst = ((bytes[i] >> 3) & 7) | ((rex & 4) << 1);
    const unsigned lhs = (~bytes[i - 2] & 120) >> 3;
    const unsigned rhs = (bytes[i] & 7) | ((rex & 1) << 3);
    unsigned inputs = (1u << dst) | (1u << lhs);
    unsigned length = i + 1;
    if (bytes[i] < 0xc0) {
        access = decode_address(bytes, i, rex, {.width = packed ? 16u : 4u, .unaligned = packed});
        if (!access.length) return {};
        length = access.length;
    } else if (op == 0x2a) {
        access.inputs = 1u << rhs; // VCVTSI2SS uses a GPR
    } else {
        inputs |= 1u << rhs; // VSUBSS reads an XMM register
    }
    return {length, dst, uint16_t(inputs), lhs, rhs, op, false, packed};
}

// Memory scalar arithmetic is delegated to legacy SSE in the reference.
// Require the same destructive operand and a zero high half. Restrict the
// direct form to ordinary finite arithmetic with no observable MXCSR change.
inline FexFloat decode_scalar_access(std::span<const uint8_t> bytes, FexOperand& access) {
    if (bytes.size() < 4 || bytes[0] != 0xc5 || (bytes[1] & 7) != 2) return {};
    const unsigned opcode = bytes[2], lhs = (~bytes[1] & 120) >> 3;
    if (opcode != 0x58 && opcode != 0x59 && opcode != 0x5e) return {};
    access = decode_address(bytes, 3, (~bytes[1] >> 5) & 4, {.width = 4});
    if (!access.length || lhs != access.reg) return {};
    return {access.length, lhs, uint16_t(1u << lhs), lhs, 0, opcode, false};
}

inline bool checked_scalar(const FexFloat& fp, uint64_t (*xmm)[2], uint32_t& mxcsr,
                           const uint64_t loaded, bool pair) {
    if (pair) {
        // A register FMA or arithmetic consuming a preceding VMOVSS/SD.
        // Commit both destinations together only after the helper succeeds.
        if (!fp.execute(xmm, mxcsr, &loaded)) return false;
        xmm[fp.rhs][0] = loaded;
        xmm[fp.rhs][1] = 0;
        return true;
    }
    auto ordinary = [](uint32_t word) {
        const auto e = word >> 23 & 255;
        return !(word << 1) || (e && e != 255);
    };
    uint64_t* dst = xmm[fp.dest];
    if (!ordinary(dst[0]) || !ordinary(loaded)) return false;
    const uint64_t saved = dst[0];
    uint32_t status = mxcsr;
    if (!fp.execute(xmm, status, &loaded)) return false;
    if (status == mxcsr && ordinary(dst[0])) return true;
    // Merge source aliases dest, so the remaining lanes are unchanged.
    dst[0] = saved;
    return false;
}

}
