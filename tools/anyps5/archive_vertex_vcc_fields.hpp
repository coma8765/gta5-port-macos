#pragma once
#include "archive_smem.hpp"
#include <bitset>

namespace archive_graphics {
// A uniform split between two immediate field groups on one direct view.
// Bind exact subspans. For the inactive arm every slot aliases bytes that
// the active arm already needs, even when the skipped offset is invalid.
struct VertexVccFields {
    unsigned first, second, wide, single, block, quad;
    ScalarOffset nonzero;
    std::bitset<108> written{};

    static std::optional<VertexVccFields> prove(const ShaderRecompiler::RdnaProgram& program,
            unsigned first, unsigned second, unsigned join, unsigned test, const Read& control,
            const ScalarMemory& sm) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        if (second < first+24 || join < second+20) return {};
        const unsigned base = control.sgpr+8;
        if (!sm.direct(base,4)) return {};
        auto load = [&](unsigned pc, RdnaOpcode op, unsigned count, bool vcc = false) {
            const auto* i = at(pc);
            if (!i || i->op != op || i->family != F::SMEM || i->wordCount != 2 ||
                i->dataDwordCount != count || i->source0.kind != K::ScalarRegister ||
                i->source0.reg != base || (i->rawWords[0] & 0x3e000u) ||
                (i->rawWords[1] & 0xfff00003u) != 0xfa000000u) return false;
            if (vcc) return i->destination.kind == K::VccLo;
            const unsigned dst = i->destination.reg;
            return i->destination.kind == K::ScalarRegister && dst+count <= 106 &&
                   !(dst%4) && (dst+count <= base || dst >= base+4);
        };
        if (!load(first,SBufferLoadDwordx8,8) || !load(first+8,SBufferLoadDword,1,true) ||
            !load(second,SBufferLoadDwordx16,16) || !load(second+8,SBufferLoadDwordx4,4)) return {};
        const auto a = at(second)->destination.reg, b = at(second+8)->destination.reg;
        if (a < b+4 && b < a+16) return {};
        for (auto [start,end] : {std::pair{first,second-4},{second,join}}) {
            const auto* wait = at(start+16);
            if (!wait || wait->op != SWaitcnt || wait->rawWords[0] != 0xbf8cc07fu) return {};
            for (auto pc = start+20; pc < end;) {
                const auto* i = at(pc);
                if (!i || !i->wordCount || i->destination.kind != K::VectorRegister ||
                    (i->family != F::VOP1 && i->family != F::VOP2 && i->family != F::VOP3))
                    return {};
                pc += 4*i->wordCount;
            }
        }
        using E = ScalarOffset;
        return VertexVccFields{first,second,unsigned(at(first)->memoryOffset),
            unsigned(at(first+8)->memoryOffset),unsigned(at(second)->memoryOffset),
            unsigned(at(second+8)->memoryOffset),
            E::combine(E::bit_and,{{{E::loaded,test}}},{{{E::literal,0x7fffffffu}}})};
    }

    bool accepts(unsigned pc) const {
        return (pc >= first && pc <= first+16) || (pc >= second && pc <= second+16);
    }

    void issue(ScalarMemory& sm, std::vector<Read>& reads, std::string& args,
               const ShaderRecompiler::RdnaInstruction& i, unsigned dst) {
        using E = ScalarOffset;
        // Split the x16 into two x8 bindings so even its upper half can
        // alias the active x8. Both halves remain pending until one drain.
        const unsigned count = std::min(8u,unsigned(i.dataDwordCount));
        for (unsigned j = 0; j < i.dataDwordCount; j += count) {
            const unsigned yes = count == 1 ? single : wide;
            const unsigned no = count == 4 ? quad : block+4*j;
            // Use the overwritten destination to carry the symbolic offset
            // into load(). It cannot alias the descriptor or a pending word.
            sm.define(dst+j,E::three(E::select,nonzero,{{{E::literal,yes}}},{{{E::literal,no}}}));
            sm.load(reads,args,true,i.source0.reg,dst+j,count,0,dst+j);
            for (unsigned n = 0; n < count; ++n) written.set(dst+j+n);
        }
    }

    void discard(auto save) {
        for (unsigned n = 0; n < written.size(); ++n)
            if (written[n]) save(n,{});
        written.reset();
    }
};
}
