#pragma once
#include "archive_smem.hpp"

namespace archive_graphics {
// The scalar count also supplies the reciprocal. The intervening XYZW
// snapshots s[0:3] before BFM reuses s0 and before the two private votes.
struct VertexExponent {
    unsigned start;
    bool reversed{};

    static VertexExponent begin(const ShaderRecompiler::RdnaProgram& program,
                                const ShaderRecompiler::RdnaInstruction& i, unsigned target,
                                const ScalarMemory& sm, const auto& vm, std::span<const Read> reads,
                                std::span<const unsigned> mandatory, auto require) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        const unsigned pc = i.programCounter;
        // Join after the first product, the index, or both selected
        // components. A longer arm must still prove its exit separately.
        require(pc >= 20 && (target == pc+20 || target == pc+180 ||
                             target == pc+216 || target == pc+220));
        auto at = [&](unsigned back, RdnaOpcode op, unsigned raw) {
            const auto* p = FindInstructionAtProgramCounter(program,pc-back);
            require(p && p->op == op && p->rawWords[0] == raw && p->wordCount == (back == 16 ? 2 : 1));
            return p;
        };
        at(20,SCmpGtU32,0xbf088004u); // s4 > 0, unsigned
        require(at(16,BufferLoadFormatXyzw,0xe00c2000u)->rawWords[1] == 0x06000000u);
        require(at(8,SCbranchScc0,0xbf840000u | ((target-pc+4)/4))->branchTarget == target);
        at(4,VCvtF32U32,0x7e100c04u);
        const auto count = sm.value(4);
        require(count.terms.size() == 1 && count.terms[0].op == ScalarOffset::loaded &&
                !count.terms[0].word);
        const unsigned n = count.terms[0].value;
        require(std::ranges::find(mandatory,n) != mandatory.end() &&
                reads[n].prefix() && reads[n].sgpr == 4 && !reads[n].offset && reads[n].bytes == 4);
        require(vm.issued == vm.retired+1);
        for (unsigned j = 0; j < 4; ++j) require(vm.pending[j] == vm.issued);

        // Inline positive constants only. BFM masks both counts to five
        // bits and preserves SCC. Only the exponent mask is useful here.
        const auto& a = i.source0;
        const auto& b = i.source1;
        require(i.family == RdnaInstructionFamily::SOP2 && i.wordCount == 1 && i.sourceCount == 2 &&
                i.destination.kind == K::ScalarRegister && !i.destination.reg &&
                a.kind == K::IntegerInlineConstant && a.value <= 64 && (a.value & 31) == 8 &&
                b.kind == K::IntegerInlineConstant && b.value <= 64 && (b.value & 31) == 23 &&
                i.rawWords[0] == (0x92000000u | (128+b.value)<<8 | (128+a.value)));
        return {pc};
    }

    // The conditional VCC pair uses a direct prefix already required on
    // both paths. Reuse the existing guarded retirement, never add a read.
    unsigned pair_slot(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm,
                       std::span<const Read> reads, std::span<const unsigned> mandatory,
                       auto require) const {
        const unsigned base = i.source0.reg;
        require(i.programCounter == start+20 && (base == 24 || base == 28) && sm.direct(base,4) &&
                i.rawWords[0] == (0xf4241a80u | base>>1) && i.rawWords[1] == 0xfa000050u);
        for (unsigned n : mandatory) {
            const auto& r = reads[n];
            if (r.prefix() && r.sgpr == base-8 && r.offset+r.bytes >= 88) return r.slot;
        }
        throw std::runtime_error("exponent pair requires mandatory buffer coverage at byte " +
                                 std::to_string(i.programCounter));
    }

    // A straight-line prefix. Ordinary ALU lowering still validates every
    // read and destination, including old VDST and pending VM results.
    bool accepts(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm,
                 bool waiting) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        const unsigned delta = i.programCounter-start;
        auto one = [&](RdnaOpcode op, unsigned word) {
            return i.op == op && i.wordCount == 1 && i.rawWords[0] == word;
        };
        auto two = [&](RdnaOpcode op, unsigned word, unsigned ext) {
            return i.op == op && i.wordCount == 2 && i.rawWords[0] == word && i.rawWords[1] == ext;
        };
        auto magnitude = [&](unsigned word) {
            return two(VMulF32,word,0x26862600u) && i.destination.clamp && i.source1.absolute &&
                   sm.value(0) == ScalarOffset{{{ScalarOffset::literal,0x7f800000u}}};
        };
        auto sign = [&](unsigned word, unsigned ext) {
            return i.op == VBfiB32 && i.wordCount == 3 && i.rawWords[0] == word &&
                   i.rawWords[1] == ext && i.rawWords[2] == 0x80000000u;
        };
        if (waiting != (delta >= 28 && delta <= 52)) return false;
        switch (delta) {
        case 4: return one(VCvtF32U32,0x7e0a0d05u);
        case 8: return one(SWaitcnt,0xbf8c3f70u);
        case 12: return magnitude(0x100802f9u);
        case 20: return i.op == SBufferLoadDwordx2 && i.destination.kind == RdnaOperandKind::VccLo;
        case 28: return one(VRcpF32,0x7e225508u);
        case 32: return magnitude(0x102400f9u);
        case 40: return sign(0xd54a0010u,0x041202ffu);
        case 52: return one(SWaitcnt,0xbf8cc07fu);
        case 56: return two(VMulF32,0x1008d6f9u,0x8686066au);
        case 64: return one(VMulF32,0x10222305u);
        case 68: return sign(0xd54a0013u,0x044a00ffu);
        case 80: return one(VTruncF32,0x7e204310u);
        case 84: return one(VRcpF32,0x7e245504u);
        case 88: return one(VTruncF32,0x7e224311u);
        case 92: return one(VTruncF32,0x7e264313u);
        // Keep the two sign predicates distinct from the VCC index vote.
        case 96: return two(VCmpGtF32,0x7c0820f9u,0x06868280u);
        case 104: return one(VMulF32,0x10242503u);
        case 108:
            reversed = i.rawWords[1] == 0x40021111u;
            return two(VMacF32,0xd51f0005u,reversed ? 0x40021111u : 0x20022308u);
        case 116: return two(VCmpGtF32,0x7c0826f9u,0x06868080u);
        case 124: return one(VMulF32,0x10262113u);
        case 128: return one(VTruncF32,0x7e104312u);
        case 132: return one(VCvtU32F32,0x7e0a0f05u);
        case 136: return one(VCmpGtF32,0x7c082680u);
        case 140: return two(VMadF32,0xd5410004u,reversed ? 0x240e1104u : 0x440e0908u);
        case 148: return one(VSubNcU32,0x4c060a80u);
        case 152: return one(VCvtU32F32,0x7e080f04u);
        case 156: return two(VAdd3U32,0xd76d0003u,0x040d8204u);
        case 164: return two(VMulLoU32,0xd5690004u,0x00020804u);
        case 172: return one(VCndmaskB32,0x02060705u);
        case 176: return one(VAddNcU32,reversed ? 0x4a060704u : 0x4a060903u);
        // A further XY needs the ordinary SCC pair's mandatory view
        // check as well. An unconditional branch into a second arm is
        // outside this proof, even when the load could be covered.
        case 180: return two(BufferLoadFormatXy,0xe0042000u,0x80020303u);
        case 188: return one(SWaitcnt,0xbf8c3f70u);
        case 192: return one(VSubF32,0x081008f2u);
        case 196: return one(VSubF32,0x080a06f2u);
        case 200: return two(VCndmaskB32,0xd5010004u,0x000a1104u);
        case 208: return two(VCndmaskB32,0xd5010003u,0x00020b03u);
        default: return false;
        }
    }
};
}
