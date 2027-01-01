#pragma once
#include "archive_bindings.hpp"
#include <bitset>
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// A whole-wave SCC0 skip around a direct VCC data load. The branch
// handler snapshots the unsigned comparison before the arm starts.
struct VertexSccPair {
    unsigned slot;
    unsigned comparisons{};
    enum class XY { unused, pending, retired };
    XY xy = XY::unused;

    // IDXEN alone, zero immediate and scalar offsets. The ordinary
    // buffer path checks the index before replacing either destination.
    static bool direct_xy(const ShaderRecompiler::RdnaInstruction& i, const ScalarMemory& sm) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        const unsigned base = i.source1.reg;
        return i.op == RdnaOpcode::BufferLoadFormatXy && i.family == RdnaInstructionFamily::MUBUF &&
               i.wordCount == 2 && i.dataDwordCount == 2 && i.idxen && !i.offen &&
               i.source0.kind == K::VectorRegister && i.source1.kind == K::ScalarRegister &&
               i.destination.kind == K::VectorRegister && i.destination.reg < 255 &&
               !(base & 3) && sm.direct(base,4) && i.rawWords[0] == 0xe0042000u &&
               i.rawWords[1] == (0x80000000u | (base >> 2) << 16 |
                                 i.destination.reg << 8 | i.source0.reg);
    }

    static VertexSccPair prove(const ShaderRecompiler::RdnaProgram& program,
            const ShaderRecompiler::RdnaInstruction& load, unsigned target,
            const ScalarMemory& sm, std::span<const Read> reads,
            std::span<const unsigned> mandatory, auto require) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        const auto ops = std::span(program.instructions);
        const auto pos = &load - ops.data();
        require(pos >= 3);
        const auto& branch = ops[pos-2];
        const auto& convert = ops[pos-1];
        require(branch.op == SCbranchScc0 && branch.wordCount == 1 && branch.branchTarget == target &&
                target > load.programCounter+8 && convert.op == VCvtF32U32 && convert.wordCount == 1 &&
                convert.source0.kind == K::ScalarRegister);

        // Only independent vector work and a VM-only drain may separate
        // the reaching SCC writer from its branch. No other control edge.
        auto n = pos-2;
        while (n && ops[n-1].op != SCmpGtU32) {
            const auto& gap = ops[--n];
            require((gap.op == SWaitcnt && gap.rawWords[0] == 0xbf8c3f70u) ||
                    (gap.destination.kind == K::VectorRegister &&
                     (gap.op == BufferLoadFormatXyzw || gap.op == VMulF32 ||
                      gap.op == VBfiB32 || gap.op == VTruncF32)));
        }
        require(n != 0);
        const auto& cmp = ops[n-1];
        const unsigned src = convert.source0.reg;
        require(cmp.wordCount == 1 && cmp.source0.kind == K::ScalarRegister &&
                cmp.rawWords[0] == (0xbf088000u | src));
        const auto value = sm.value(src);
        require(value.terms.size() == 1 && value.terms[0].op == ScalarOffset::loaded &&
                !value.terms[0].word);
        const auto index = value.terms[0].value;
        require(std::ranges::find(mandatory,index) != mandatory.end() &&
                reads[index].prefix() && !reads[index].offset && reads[index].bytes == 4);

        // bind() exposes [0,offset+bytes) for direct immediate buffer
        // requests. Both words must already fit a mandatory retired slot.
        // The existing guarded pair path emits conditional reads only.
        const unsigned base = load.source0.reg;
        require(load.op == SBufferLoadDwordx2 && load.wordCount == 2 && load.dataDwordCount == 2 &&
                load.destination.kind == K::VccLo && load.source0.kind == K::ScalarRegister &&
                !(base & 3) && sm.direct(base,4) &&
                load.rawWords[0] == (0xf4241a80u | (base >> 1)) &&
                (load.rawWords[1] & 0xfff00003u) == 0xfa000000u);
        for (unsigned id : mandatory) {
            const auto& r = reads[id];
            if (r.prefix() && r.sgpr == base-8 && r.offset+r.bytes >= load.memoryOffset+8)
                return {r.slot};
        }
        throw std::runtime_error("SCC pair requires mandatory buffer coverage at byte " +
                                 std::to_string(load.programCounter));
    }

    // Explicit SDWA predicates in s[0:1], s[2:3], s[4:5] are private
    // to this arm. They neither read nor replace either pending VCC word.
    bool compare(const ShaderRecompiler::RdnaInstruction& i, bool waiting,
                 const ScalarMemory& sm, std::span<const IndexedBuffer> buffers,
                 const std::bitset<32>& mandatory_xy, auto require) {
        using namespace ShaderRecompiler;
        using K = RdnaOperandKind;
        if (i.op == RdnaOpcode::BufferLoadFormatXy) {
            require(!waiting && xy == XY::unused && direct_xy(i,sm));
            const unsigned root = i.source1.reg-8;
            // A scalar prefix, a typed view or an earlier conditional
            // request cannot justify a formatted binding on the skip.
            // Reuse the exact existing key without increasing its extent.
            if (!mandatory_xy.test(root) || !std::ranges::any_of(buffers,[&](const IndexedBuffer& b) {
                    return b.descriptor == DescriptorRef{-1,root} && !b.base_offset &&
                           b.typed == TypedFormat::none && b.formatted_words == 2 &&
                           !b.formatted_offset && b.extent == 8;
                }))
                throw std::runtime_error("SCC XY requires unconditional formatted view at byte " +
                                         std::to_string(i.programCounter));
            xy = XY::pending;
            return false;
        }
        if (xy == XY::pending) {
            // Let the ordinary VM handler retire both words on this edge.
            // A join before this drain is rejected by VectorMemory::guard.
            require(i.op == RdnaOpcode::SWaitcnt && i.wordCount == 1 && i.rawWords[0] == 0xbf8c3f70u);
            xy = XY::retired;
            return false;
        }
        if (i.op != RdnaOpcode::VCmpGtF32) {
            require((waiting && i.op == RdnaOpcode::SWaitcnt) ||
                    (i.destination.kind == K::VectorRegister &&
                     (i.family == RdnaInstructionFamily::VOP1 || i.family == RdnaInstructionFamily::VOP2 ||
                      i.family == RdnaInstructionFamily::VOP3)));
            return false;
        }
        const unsigned dst = 2*comparisons;
        require(waiting && comparisons < 3 && i.wordCount == 2 && i.family == RdnaInstructionFamily::VOPC &&
                i.destination.kind == K::ScalarRegister && i.destination.reg == dst &&
                i.source0.kind == K::IntegerInlineConstant && !i.source0.value &&
                i.source1.kind == K::VectorRegister &&
                i.rawWords[0] == (0x7c0800f9u | (i.source1.reg << 9)) &&
                i.rawWords[1] == (0x06868080u | (dst << 8)));
        ++comparisons;
        return true;
    }
};
}
