#pragma once
#include "vector.hpp"

namespace ps5::cpu {
// Scalar operations run on the resident split-AVX frame. The caller clears
// YMMH only on success. A decline leaves both the frame and MXCSR untouched.
struct FexFloat {
    unsigned length{}, dest{};
    uint16_t inputs{};
    unsigned lhs{}, rhs{}, opcode{};
    bool fp64{};

    bool execute(uint64_t (*xmm)[2], uint32_t& mxcsr) const {
        if (!length || (mxcsr & ~63u) != 0x1f80) return false;
        uint32_t status = mxcsr;
        const unsigned merge = opcode >= 0xa9 ? dest : lhs;
        auto apply = [&](auto low) {
            using Word = decltype(low);
            const Word a = xmm[lhs][0], b = xmm[rhs][0];
            constexpr Word sign = Word{1} << (sizeof(Word) * 8 - 1);
            Word flip_product = 0, flip_sum = 0;
            Word addend = b;
            switch (opcode) {
            case 0x58: // 1 * a + b retains the first NaN payload.
                low = 0x3f800000;
                break;
            case 0x59: // Add zero with the product's sign to preserve -0.
                low = b;
                addend = (a ^ b) & sign;
                break;
            case 0x5e:
                return divide(xmm, status, a, b);
            default:
                if (opcode & 4) flip_product = sign;
                if (opcode & 2) flip_sum = sign;
                break;
            }
            if (!fma213_nonfinite(low, a, addend, status, flip_product, flip_sum)) {
                low ^= flip_product;
                if (!fused_scalar(low, a, addend ^ flip_sum, status, true)) return false;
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
}
