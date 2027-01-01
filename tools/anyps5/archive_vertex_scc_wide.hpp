#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// Whole-wave SCC0 fallthrough. Neither the comparison nor the x16 can
// depend on a binding introduced by the conditional arm itself.
struct VertexSccWide {
    using Instruction = ShaderRecompiler::RdnaInstruction;
    unsigned dst, slot, first;
    bool waiting = true;

    static VertexSccWide prove(const Instruction* cmp, const Instruction& load, unsigned target,
            const ScalarMemory& sm, std::span<const Read> reads, std::span<const unsigned> mandatory,
            auto check) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        // cmp was executed outside any guard. Walk only through vector
        // work that neither updates SCC nor replaces the comparison word.
        check(cmp && cmp+1 < &load && cmp->op == SCmpGtU32 && cmp->wordCount == 1);
        const unsigned reg = cmp->rawWords[0] & 255;
        check(cmp->rawWords[0] == (0xbf088000u | reg) && reg <= 106);
        const auto value = sm.value(reg);
        check(value.terms.size() == 1 && value.terms.front().op == ScalarOffset::loaded);
        const auto n = value.terms.front().value;
        check(n < reads.size() && reads[n].prefix() && reads[n].bytes == 4 &&
              std::ranges::find(mandatory,n) != mandatory.end());
        const auto& branch = *(&load-1);
        check(branch.op == SCbranchScc0 && branch.wordCount == 1 && branch.branchTarget == target &&
              branch.programCounter+4 == load.programCounter && target > load.programCounter+12);
        for (auto* i = cmp+1; i != &branch; ++i) {
            if (i->op == SWaitcnt && i->rawWords[0] == 0xbf8c3f70u) continue;
            check(i->destination.kind == K::VectorRegister &&
                  (i->op == VMulF32 || i->op == VMacF32 || i->op == VMadF32 || i->op == VAddF32 ||
                   i->op == VSubrevF32 || i->op == VFloorF32 || i->op == VFractF32 ||
                   i->op == VSqrtF32 || i->op == VRsqF32 || i->op == VMinF32 ||
                   i->op == BufferLoadFormatXyz || i->op == ImageSample));
        }

        const unsigned base = load.source0.reg, dst = load.destination.reg;
        check(load.wordCount == 2 && load.dataDwordCount == 16 &&
              load.source0.kind == K::ScalarRegister && !(base % 4) && sm.direct(base,4) &&
              load.destination.kind == K::ScalarRegister && !(dst % 4) && dst+16 <= 106 &&
              (dst+16 <= base || base+4 <= dst) &&
              load.rawWords[0] == (0xf4300000u | (dst << 6) | (base >> 1)) &&
              (load.rawWords[1] & 0xfff00003u) == 0xfa000000u);
        for (unsigned index : mandatory) {
            const auto& r = reads[index];
            if (r.prefix() && r.sgpr == base-8 && r.offset+r.bytes >= load.memoryOffset+64)
                return {dst,r.slot,load.memoryOffset/4};
        }
        throw std::runtime_error("SCC0 x16 requires a covering unconditional buffer prefix at byte " +
                                 std::to_string(load.programCounter));
    }

    void discard(auto save) const {
        for (unsigned j = 0; j < 16; ++j) save(dst+j,{});
    }

    // Require the adjacent full LGKM drain. Keep the captured condition
    // even if the load replaces the SGPR that supplied the comparison.
    bool advance(const Instruction& i, const std::string& condition, auto save, auto emit, auto check) {
        using enum ShaderRecompiler::RdnaOpcode;
        if (waiting) {
            check(i.op == SWaitcnt && i.wordCount == 1 && i.rawWords[0] == 0xbf8cc07fu);
            for (unsigned j = 0; j < 16; ++j)
                save(dst+j,emit("(" + condition + ") ? b" + std::to_string(slot) +
                                "[" + std::to_string(first+j) + "] : 0u"));
            waiting = false;
            return true;
        }
        // No alternate exits or scalar side effects. Ordinary vector
        // lowering checks each source and merges the VGPRs at the join.
        check(i.destination.kind == ShaderRecompiler::RdnaOperandKind::VectorRegister &&
              (i.op == VMovB32 || i.op == VMadF32 || i.op == VMacF32 || i.op == VMulF32));
        return false;
    }
};
}
