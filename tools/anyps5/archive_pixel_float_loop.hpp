#pragma once
#include "archive_pixel_exports.hpp"

namespace archive_graphics {

// Arithmetic certificate only. The CFG validator must separately prove that
// the seed reaches the header, the step is the only counter write on every
// back edge, and EXEC and the scalar definition survive. Never persist a
// specialization in MetalStage: ordinary bind() rechecks predicates, not bits.
class PixelFloatBound {
    using Inst = ShaderRecompiler::RdnaInstruction;
    using O = ShaderRecompiler::RdnaOpcode;
    using K = ShaderRecompiler::RdnaOperandKind;
    using F = ShaderRecompiler::RdnaInstructionFamily;

    struct Source {
        unsigned load, root, slot, offset, bits, mode;
        std::array<uint32_t,4> view;
        bool operator==(const Source&) const = default;
    };
    Source source;
    unsigned reg;
    static void check(bool ok) {
        if (!ok) throw ScalarMemory::DataflowError();
    }

    static Source resolve(unsigned reg, const ScalarMemory& sm, std::span<const Read> reads,
                          const PixelRequest& request) {
        // Direct S_BUFFER_LOAD_DWORDX2, high word only. value() checks
        // readiness, read() excludes derived expressions and dead definitions.
        check(request.verified_draw && request.float_mode && !(*request.float_mode & 3u) &&
              reg < 106 && (reg & 1));
        const auto value = sm.value(reg);
        check(value.terms.size() == 1);
        const auto [op,load,word] = value.terms.front();
        check(op == ScalarOffset::loaded && word == 1 && load < reads.size());
        const auto& r = reads[load];
        check(r.prefix() && r.parent == -1 && !r.parent_word && !r.program && r.bytes == 8 &&
              !r.predicate && !r.expected_zero_f32 && !(r.offset & 3) &&
              sm.read(reg) == "b" + std::to_string(r.slot) + "[" +
                              std::to_string(r.offset/4+1) + "]");
        const auto prior = reads.first(load+1);
        const auto buffers = archive_graphics::bind(prior,request.users,request.memory);
        return {load,r.sgpr,r.slot,r.offset,resolve_word(value,prior,buffers,request.users),
                *request.float_mode,descriptor<4>({-1,r.sgpr},prior,buffers,request.users)};
    }

public:
    PixelFloatBound(unsigned scalar, const ScalarMemory& sm, std::span<const Read> reads,
                    const PixelRequest& request)
        : source(resolve(scalar,sm,reads,request)), reg(scalar) {}

    // Re-resolve before use, including after a slot grows. No pointers into
    // caller storage survive. This is an upper bound, never a loop limit.
    unsigned maximum(const Inst& seed, const Inst& test, const Inst& step,
                     const ScalarMemory& sm, std::span<const Read> reads,
                     const PixelRequest& request) const {
        check(source == resolve(reg,sm,reads,request));
        const unsigned counter = seed.destination.reg;
        check(seed.unsupportedReason.empty() && test.unsupportedReason.empty() &&
              step.unsupportedReason.empty() && seed.programCounter < test.programCounter &&
              test.programCounter < step.programCounter && seed.op == O::VMovB32 &&
              seed.family == F::VOP1 && seed.destination.kind == K::VectorRegister &&
              counter < 256 && test.family == F::VOPC && test.wordCount == 1 &&
              test.destination.kind == K::VccLo && test.source1.kind == K::VectorRegister &&
              test.source1.reg == counter && step.op == O::VAddF32 && step.family == F::VOP2 &&
              step.wordCount == 1 && step.destination.kind == K::VectorRegister &&
              step.destination.reg == counter && step.source1.kind == K::VectorRegister &&
              step.source1.reg == counter && (step.rawWords[0] & 511u) == 242); // +1.0
        const bool one = seed.wordCount == 1 && (seed.rawWords[0] & 511u) == 242;
        // Whole-DWORD SDWA move with NEG only, from the same scalar.
        check(one || (seed.wordCount == 2 && (seed.rawWords[0] & 511u) == 249 &&
                      seed.rawWords[1] == (0x00960600u | reg)));
        const bool inclusive = test.op == O::VCmpGeF32 && test.source0.kind == K::ScalarRegister &&
                               test.source0.reg == reg;
        check(inclusive || (!one && test.op == O::VCmpGtF32 &&
                            (test.rawWords[0] & 511u) == 128));

        // Reject nonfinite and mode-sensitive subnormal operands before
        // any host float operation. Negative limits take neither body.
        const auto magnitude = source.bits & 0x7fffffffu;
        check(magnitude < 0x7f800000u && (!magnitude || magnitude >= 0x00800000u));
        const float x = std::bit_cast<float>(source.bits);
        if (x < 0 || (one && x < 1) || (!inclusive && x == 0)) return 0;
        constexpr unsigned exact = 1u << 24;
        check(inclusive ? x < exact : x <= exact);
        // While negative, adding one is exact up to the final crossing
        // (subtracting one reduces magnitude without losing fraction bits).
        // From any nonnegative crossing, monotonic rounding gives c[n] >= n
        // through 2^24, since every such integer is exactly representable.
        // A rounded comparison may exit earlier. At 2^24 + 1 ties can stall.
        const unsigned crossing = one ? 0u : unsigned(std::ceil(x));
        return crossing + (inclusive ? unsigned(x) + unsigned(!one) : 0u);
    }
};
}
