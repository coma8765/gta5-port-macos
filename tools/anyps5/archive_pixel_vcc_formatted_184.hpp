#pragma once

#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// The VCC routes own one direct indexed view independently of their
// common scalar children. The index is lane-local. The binder checks
// every record and the normal buffer emitter guards each actual index.
struct PixelVccFormatted184 {
    unsigned left{}, right{};

    bool load(unsigned pc) const { return left && (pc == left || pc == right); }

    bool step(const ShaderRecompiler::RdnaProgram& program, const ShaderRecompiler::RdnaInstruction& i,
              unsigned first, unsigned other, unsigned join, bool alternate, const ScalarMemory& sm) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        using O = RdnaOpcode;
        const unsigned pc = i.programCounter;
        if (left) {
            const auto read = alternate ? right : left;
            if (pc == right && alternate) return sm.direct(i.source1.reg,4);
            return pc == read+8 || pc == read+12;
        }
        if (alternate || i.op != O::BufferLoadFormatX || pc < first+64 ||
            pc+20 > other-8 || other+(pc-first)+20 > join || !sm.direct(i.source1.reg,4))
            return false;
        const auto peer = other+(pc-first);
        auto at = [&](unsigned p) { return FindInstructionAtProgramCounter(program,p); };
        // Both prefixes have already been checked. Neither scalar quad
        // on the second route may replace the entry V# before the load.
        for (auto addr : {other,other+12}) {
            const auto* def = at(addr);
            if (!def) return false;
            const auto dst = def->destination.reg;
            if (dst < i.source1.reg+4 && i.source1.reg < dst+4) return false;
        }
        for (unsigned addr : {pc,peer}) {
            const auto* mad = at(addr-12);
            const auto* cvt = at(addr-4);
            const auto* x = at(addr);
            const auto* wait = at(addr+8);
            const auto* cmp = at(addr+12);
            // A different live VGPR is not the index produced on this route.
            // Follow the waited high word through MAD and conversion to X.
            if (!mad || !cvt || !x || !wait || !cmp || !mad->unsupportedReason.empty() ||
                mad->op != O::VMadF32 || mad->wordCount != 2 ||
                mad->destination.kind != K::VectorRegister || mad->source0.kind != K::VccHi ||
                mad->source1.kind != K::VectorRegister || mad->source2.kind != K::VectorRegister ||
                mad->rawWords[1] != at(pc-12)->rawWords[1] ||
                mad->rawWords[0] != (0xd5410000u | mad->destination.reg) ||
                mad->rawWords[1] != (107u | ((256u+mad->source1.reg)<<9) | ((256u+mad->source2.reg)<<18)) ||
                cvt->source0.reg != mad->destination.reg || cvt->destination.kind != K::VectorRegister ||
                cvt->rawWords[0] != (0x7e000f00u | (cvt->destination.reg<<17) | cvt->source0.reg) ||
                !cvt->unsupportedReason.empty() ||
                !x->unsupportedReason.empty() || !wait->unsupportedReason.empty() ||
                !cmp->unsupportedReason.empty() || cvt->op != O::VCvtU32F32 || cvt->wordCount != 1 ||
                cvt->source0.kind != K::VectorRegister || x->op != O::BufferLoadFormatX ||
                x->family != RdnaInstructionFamily::MUBUF || x->wordCount != 2 || x->dataDwordCount != 1 ||
                !x->idxen || x->offen || x->memoryOffset ||
                x->rawWords[0] != 0xe0002000u || x->source1.reg%4 ||
                x->rawWords[1] != (0x80000000u | ((x->source1.reg/4)<<16) |
                                   (x->destination.reg<<8) | x->source0.reg) ||
                x->source1.kind != K::ScalarRegister || x->source1.reg != i.source1.reg ||
                x->source0.kind != K::VectorRegister || x->destination.kind != K::VectorRegister ||
                x->source0.reg != cvt->destination.reg || x->destination.reg != x->source0.reg ||
                wait->op != O::SWaitcnt || wait->wordCount != 1 || wait->rawWords[0] != 0xbf8c3f70u ||
                cmp->op != O::VCmpNltF32 || cmp->wordCount != 2 ||
                cmp->source0.kind != K::VectorRegister || cmp->source0.reg != x->destination.reg ||
                cmp->destination.kind != K::VccLo || cmp->source1.kind != K::IntegerInlineConstant ||
                cmp->source1.value || cmp->rawWords[0] != 0x7c1d00f9u ||
                cmp->rawWords[1] != (0x86060000u | x->destination.reg)) return false;
        }
        left = pc;
        right = peer;
        return true;
    }
};
}
