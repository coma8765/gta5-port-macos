#pragma once
#include "archive_pixel_dual_scc_pair.hpp"

namespace archive_graphics {
// A live wave sees one scalar decision, independent of the two earlier
// coverage votes. Nothing here proves that a live wave exists at bind time.
struct PixelPairCompare {
    unsigned compare{};

    bool contains(unsigned pc) const {
        return compare && pc >= compare && pc <= compare+136;
    }

    void match(const ShaderRecompiler::RdnaProgram& program, unsigned pc,
               const PixelCoverage& coverage, const PixelPredicates& pred,
               const ScalarMemory& sm, std::span<const Read> reads) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        const auto at = [&](unsigned addr) { return FindInstructionAtProgramCounter(program,addr); };
        const auto exact = [&](unsigned addr, unsigned lo, unsigned hi = 0) {
            const auto* i = at(addr);
            return i && i->wordCount == (hi ? 2 : 1) && i->rawWords[0] == lo &&
                   (!hi || i->rawWords[1] == hi);
        };
        const auto p = pc+4;
        if (!coverage.restored || !coverage.second_quad_filter || coverage.keep.empty() ||
            coverage.pair != 12 || p+140 >= coverage.empty || !exact(pc,0x7e020280) ||
            !exact(p,0xbf071c81) || !pred.literals[28].empty()) return;
        // A copied expression or a conditional definition cannot substitute
        // for the original mandatory low DWORD. Normal lowering checks its wait.
        const auto src = sm.value(28);
        if (src.terms.size() != 1 || src.terms[0].op != ScalarOffset::loaded ||
            src.terms[0].word || src.terms[0].value >= reads.size()) return;
        const auto& r = reads[src.terms[0].value];
        if (!r.prefix() || r.sgpr || r.offset != 16 || r.bytes != 4) return;

        // Neither the quad issue nor the multiply changes SCC. The branch
        // skips a pure vector arm with two scratch literals. Both paths
        // reach the same second quad and LGKM(0), with no earlier drain.
        if (!exact(p+4,0xf4280004,0xfa000050) || !exact(p+12,0x10000b00) ||
            !exact(p+16,0xbf85001b) || at(p+16)->branchTarget != p+128 ||
            !exact(p+40,0xbeeb03ff,0x40a00000) || !exact(p+48,0xbeea03ff,0xc1200000) ||
            !exact(p+128,0xf4280104,0xfa000040) || !exact(p+136,0xbf8cc07f)) return;
        for (unsigned q = p+20; q < p+128;) {
            const auto* i = at(q);
            if (!i || !i->wordCount || !i->unsupportedReason.empty()) return;
            if (q != p+40 && q != p+48 &&
                (i->destination.kind != RdnaOperandKind::VectorRegister ||
                 (i->op != O::VMulF32 && i->op != O::VMadF32 &&
                  i->op != O::VMacF32 && i->op != O::VAddF32))) return;
            q += 4*i->wordCount;
            if (q > p+128) return;
        }
        compare = p;
    }
};
}
