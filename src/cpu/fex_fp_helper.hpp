#pragma once

#include "fex_fp.hpp"

namespace ps5::cpu {

// One continuous dispatch. No guest memory reads or Unicorn state transfers
// occur here. All source registers must already be resident at the exit RIP.
struct FexFPHelper {
    uint32_t mxcsr{};
    bool changed{};

    template<class State, class Checked>
    unsigned retire(State& cpu, Checked& run, std::span<const uint8_t> bytes) {
        if (bytes.size() < 4 || run.VectorRequest != (1ULL << 17)) return 0;
        const bool c4 = bytes[0] == 0xc4;
        const unsigned i = c4 ? 4 : 3;
        if (bytes.size() <= i || (!c4 && bytes[0] != 0xc5)) return 0;
        const bool memory = bytes[i] < 0xc0;
        if (c4 && !memory && !(bytes[1] & 64)) return 0;

        uint64_t fpcr{};
        asm volatile("mrs %0, fpcr" : "=r"(fpcr));
        if (fpcr) return 0;
        const auto live = run.VectorLive | run.VectorDirty;
        auto xmm = cpu.xmm.sse.data;
        // FEX checks bit 16 before the corrected register arithmetic guard.
        // FexFloat stages the result and flags until every input qualifies.
        FexOperand address{};
        auto op = memory ? decode_legacy_float(bytes, address) : decode_float(bytes);
        if (!memory && !op.length && bytes[i - 1] == 0x5c && (bytes[i - 2] & 7) == 2)
            op = decode_legacy_float(bytes, address);
        if (op.length && (!memory || op.memory_binary)) {
            if (!(run.VectorLive & (1ULL << 16)) || (live & op.inputs) != op.inputs ||
                (mxcsr & ~31u) != 0x1fa0) return 0;
            const auto before = mxcsr;
            uint64_t loaded{};
            if (memory) {
                // Reuse the checked m32 captured before the native range guard.
                if constexpr (requires { run.LegacyFPSource; }) {
                    uint32_t word;
                    std::memcpy(&word, &run.LegacyFPSource, sizeof(word));
                    loaded = word;
                } else return 0;
            }
            if (!op.execute(xmm, mxcsr, memory ? &loaded : nullptr)) return 0;
            changed |= before != mxcsr;
            std::memset(cpu.avx_high[op.dest], 0, 16);
            run.VectorDirty |= 1ULL << op.dest;
            return op.length;
        }

        // Only legacy arithmetic populates LegacyFPSource immediately
        // before this guard. Exclude the other scalar and packed opcodes,
        // which use different scratch slots or have no captured operand.
        if (c4 && ((bytes[1] & 31) != 1 || (bytes[2] & 128))) return 0;
        const auto ctrl = bytes[i - 2], opcode = bytes[i - 1];
        const unsigned pp = ctrl & 3;
        // A refused scoped divide needs the checked VEX merge and MXCSR rules.
        if constexpr (requires { run.ScopedSS; })
            if (run.ScopedSS && pp == 2 && opcode == 0x5e) return 0;
        // Never reinterpret a failed corrected scalar decode as destructive SSE.
        if (pp == 2 && (opcode == 0x5c || (memory && (opcode == 0x58 || opcode == 0x59)))) return 0;
        const bool packed = pp < 2;
        if ((ctrl & 4) || (opcode != 0x58 && opcode != 0x59 && opcode != 0x5c &&
                           !(opcode == 0x5e && !packed))) return 0;
        const unsigned rex = (~bytes[1] >> 5) & (c4 ? 7 : 4);
        const unsigned dest = ((bytes[i] >> 3) & 7) | ((rex & 4) << 1);
        const unsigned rhs = (bytes[i] & 7) | ((rex & 1) << 3);
        const unsigned lhs = (~ctrl >> 3) & 15;
        if (pp != 2) {
            if (!(run.VectorLive & (1ULL << 16)) || !(live & (1u << lhs)) ||
                (mxcsr & ~31u) != 0x1fa0) return 0;
        } else if (!(run.VectorLive & (1ULL << 18)) || !(live & (1u << dest))) return 0;
        unsigned length = i + 1;
        const void* source = xmm[rhs];
        if (memory) {
            if constexpr (requires { run.LegacyFPSource; }) {
                const unsigned width = packed ? 16 : pp == 3 ? 8 : 4;
                if (sizeof(run.LegacyFPSource) < width) return 0;
                length = decode_address(bytes, i, rex, {.width = width}).length;
                if (!length) return 0;
                source = &run.LegacyFPSource;
            } else return 0;
        } else if (!(live & (1u << rhs))) return 0;
        if (pp & 1) {
            // Stage the operands before writing a possibly aliased destination.
            // A memory RHS is the exact value captured by the checked load.
            auto status = mxcsr;
            if (packed) {
                std::array<uint32_t, 8> a{}, b{}, result{};
                std::memcpy(a.data(), xmm[lhs], 16);
                std::memcpy(b.data(), source, 16);
                if (packed_double(opcode, a, b, result, status, true, false)) return 0;
                std::memcpy(xmm[dest], result.data(), 16);
            } else {
                uint64_t low = xmm[lhs][0], right;
                std::memcpy(&right, source, sizeof(right));
                if (scalar_binary64(opcode, low, right, status, true)) return 0;
                xmm[dest][0] = low;
                xmm[dest][1] = xmm[lhs][1];
            }
            changed |= status != mxcsr;
            mxcsr = status;
            std::memset(cpu.avx_high[dest], 0, 16);
        } else if (!pp) {
            // Keep nonfinite packed cases on the original fallback route.
            uint32_t a[4], b[4];
            std::memcpy(a, xmm[lhs], sizeof(a));
            std::memcpy(b, source, sizeof(b));
            for (unsigned j = 0; j < 4; ++j)
                if ((a[j] & 0x7fffffff) >= 0x7f800000 || (b[j] & 0x7fffffff) >= 0x7f800000) return 0;
            const auto before = mxcsr;
            if (!FexFloat::packed_single(xmm[dest], xmm[lhs], source, opcode, mxcsr)) return 0;
            changed |= before != mxcsr;
            std::memset(cpu.avx_high[dest], 0, 16);
        } else if (memory && pp == 2 && opcode == 0x5e) {
            // The checked FEX read populated LegacyFPSource for this RIP.
            // Unicorn delegates m32 to SSE even if VEX.vvvv differs from d.
            divide_ss_memory(xmm[dest], source);
        } else if (!legacy<float>(xmm[dest], source, packed, opcode)) return 0;
        run.VectorDirty |= 1ULL << dest;
        return length;
    }

    // Destructive SSE divide, shared with the experimental split-AVX path.
    // Requires default FPCR and a host FP environment saved by the caller.
    static void divide_ss_memory(void* dest, const void* source) {
#pragma STDC FENV_ACCESS ON
        constexpr uint32_t sign = 0x80000000, infinity = 0x7f800000, quiet = 0x00400000;
        uint32_t a, b, result;
        std::memcpy(&a, dest, sizeof(a));
        std::memcpy(&b, source, sizeof(b));
        const uint32_t x = a & ~sign, y = b & ~sign, s = (a ^ b) & sign;
        if (x > infinity || y > infinity) {
            // Pinned x86 SoftFloat pick_nan ranks quiet before signaling,
            // then larger payload, then positive sign. The quiet bit is
            // already the high significand bit, so compare before quieting.
            result = ((x > y || (x == y && a < b)) ? a : b) | quiet;
        } else if (x == y && (!x || x == infinity)) {
            result = sign | infinity | quiet; // x86 indefinite for 0/0 and Inf/Inf
        } else if (!y || x == infinity) {
            result = s | infinity;
        } else if (!x || y == infinity) {
            result = s;
        } else {
            result = std::bit_cast<uint32_t>(std::bit_cast<float>(a) / std::bit_cast<float>(b));
        }
        // SSE exceptions (including a quieted sNaN) remain in Unicorn's
        // private sse_status. STMXCSR sees the original guest status.
        std::memcpy(dest, &result, sizeof(result));
    }

private:
    // The pinned SSE helper writes only d = op(d, s), even for VEX.
    // Exceptions go to its private SoftFloat status, leaving guest MXCSR
    // unchanged. The enclosing dispatch restores the host FP environment.
    template<class Float>
    static bool legacy(void* dest, const void* source, bool packed, uint8_t opcode) {
#pragma STDC FENV_ACCESS ON
        using Word = std::conditional_t<sizeof(Float) == 8, uint64_t, uint32_t>;
        constexpr auto infinity = std::bit_cast<Word>(std::numeric_limits<Float>::infinity());
        constexpr auto mask = std::numeric_limits<Word>::max() >> 1;
        const unsigned width = packed ? 16 : sizeof(Float);
        Word a[16 / sizeof(Float)], b[16 / sizeof(Float)];
        std::memcpy(a, dest, width);
        std::memcpy(b, source, width);
        for (unsigned i = 0; i < width / sizeof(Float); ++i) {
            // Reject NaNs and infinities before host arithmetic. Finite
            // inputs and nonzero divisors cannot generate a NaN.
            if ((a[i] & mask) >= infinity || (b[i] & mask) >= infinity ||
                (opcode == 0x5e && !(b[i] & mask))) return false;
            const auto left = std::bit_cast<Float>(a[i]), right = std::bit_cast<Float>(b[i]);
            switch (opcode) {
            case 0x58: a[i] = std::bit_cast<Word>(left + right); break;
            case 0x59: a[i] = std::bit_cast<Word>(left * right); break;
            case 0x5c: a[i] = std::bit_cast<Word>(left - right); break;
            case 0x5e: a[i] = std::bit_cast<Word>(left / right); break;
            default: return false;
            }
        }
        std::memcpy(dest, a, width);
        return true;
    }
};
}
