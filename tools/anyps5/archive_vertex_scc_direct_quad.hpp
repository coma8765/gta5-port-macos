#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// One whole-wave fallthrough, two disjoint writes and one LGKM drain.
// The existing guard owns the saved VGPRs and the captured SCC expression.
struct VertexSccDirectQuad {
    using Instruction = ShaderRecompiler::RdnaInstruction;
    unsigned base, slot, limit, quad, first;
    std::optional<unsigned> wide{};
    unsigned wide_first{};
    bool retired = false;

    static bool load(const Instruction& i, unsigned base, unsigned count) {
        using K = ShaderRecompiler::RdnaOperandKind;
        const unsigned dst = i.destination.reg;
        return i.family == ShaderRecompiler::RdnaInstructionFamily::SMEM &&
            i.wordCount == 2 && i.dataDwordCount == count &&
            i.destination.kind == K::ScalarRegister && !(dst % count) && dst+count <= 106 &&
            (dst+count <= base || base+4 <= dst) &&
            i.source0.kind == K::ScalarRegister && i.source0.reg == base && i.source1.kind == K::Null &&
            i.rawWords[0] == ((count == 4 ? 0xf4280000u : 0xf4300000u) | dst << 6 | base >> 1) &&
            (i.rawWords[1] & 0xfff00003u) == 0xfa000000u &&
            i.memoryOffset == (i.rawWords[1] & 0xfffffu);
    }

    static std::optional<VertexSccDirectQuad> prove(const Instruction* cmp, const Instruction& i,
            unsigned target, const ScalarMemory& sm, std::span<const Read> reads,
            std::span<const unsigned> mandatory) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using F = RdnaInstructionFamily;
        using K = RdnaOperandKind;
        const unsigned base = i.source0.reg;
        if (!cmp || cmp+1 >= &i || cmp->op != SCmpGtU32 || cmp->wordCount != 1 ||
            cmp->source0.kind != K::ScalarRegister || cmp->source0.reg >= 106 ||
            cmp->rawWords[0] != (0xbf088000u | cmp->source0.reg) ||
            i.op != SBufferLoadDwordx4 || base%4 || !sm.direct(base,4) || !load(i,base,4))
            return {};
        const auto& branch = *(&i-1);
        if (branch.op != SCbranchScc0 || branch.wordCount != 1 || branch.branchTarget != target ||
            branch.programCounter+4 != i.programCounter || target <= i.programCounter+20) return {};

        // No intervening branches or SCC writers. Ordinary lowering already checked
        // the vector operations, including VM waits and SDWA destinations.
        for (auto p = cmp+1; p != &branch; ++p) {
            if (p->op == SWaitcnt || (p->op == SMovB32 && p->destination.kind == K::VccLo)) continue;
            if (p->family == F::VOPC && p->op == VCmpLtF32 &&
                (p->destination.kind == K::VccLo || (p->destination.kind == K::ScalarRegister &&
                 (cmp->source0.reg & ~1u) != p->destination.reg))) continue;
            if (p->destination.kind != K::VectorRegister || p->op == VMadU64U32 || p->op == VAddcU32 ||
                !(p->family == F::VOP1 || p->family == F::VOP2 || p->family == F::VOP3 ||
                  p->op == BufferLoadFormatX || p->op == ImageSample)) return {};
        }
        const auto value = sm.value(cmp->source0.reg);
        if (value.terms.size() != 1 || value.terms.front().op != ScalarOffset::loaded) return {};
        const auto n = value.terms.front().value;
        if (n >= reads.size() || reads[n].bytes != 4 || reads[n].raw ||
            std::ranges::find(mandatory,n) == mandatory.end()) return {};

        // Direct buffer slots bind [0,offset+bytes), unlike raw or
        // indirect subspans. Never extend a slot for a conditional read.
        unsigned limit = 0, slot = 0;
        for (unsigned index : mandatory) {
            const auto& r = reads[index];
            if (r.prefix() && !r.program && r.parent == -1 && !r.parent_word && r.sgpr == base-8 &&
                r.offset+r.bytes > limit) {
                limit = r.offset+r.bytes;
                slot = r.slot;
            }
        }
        if (i.memoryOffset+16 > limit) return {};
        return VertexSccDirectQuad{base,slot,limit,i.destination.reg,i.memoryOffset/4};
    }

    void discard(auto save) const {
        for (unsigned j = 0; j < 4; ++j) save(quad+j,{});
        if (wide) for (unsigned j = 0; j < 16; ++j) save(*wide+j,{});
    }

    bool advance(const Instruction& i, const std::string& bit, auto save, auto emit, auto check) {
        using enum ShaderRecompiler::RdnaOpcode;
        if (!wide) {
            const unsigned dst = i.destination.reg;
            check(i.op == SBufferLoadDwordx16 && load(i,base,16) &&
                  (dst+16 <= quad || quad+4 <= dst) && i.memoryOffset+64 <= limit);
            wide = dst;
            wide_first = i.memoryOffset/4;
            for (unsigned j = 0; j < 16; ++j) save(dst+j,{});
            return true;
        }
        if (!retired) {
            check(i.op == SWaitcnt && i.wordCount == 1 && i.rawWords[0] == 0xbf8cc07fu);
            auto bind = [&](unsigned dst, unsigned word, unsigned count) {
                for (unsigned j = 0; j < count; ++j)
                    save(dst+j,emit("(" + bit + ") ? b" + std::to_string(slot) +
                                    "[" + std::to_string(word+j) + "] : 0u"));
            };
            bind(quad,first,4);
            bind(*wide,wide_first,16);
            retired = true;
            return true;
        }
        check(i.destination.kind == ShaderRecompiler::RdnaOperandKind::VectorRegister &&
              (i.op == VAddF32 || i.op == VMadF32 || i.op == VMacF32 || i.op == VMovB32));
        return false;
    }
};
}
