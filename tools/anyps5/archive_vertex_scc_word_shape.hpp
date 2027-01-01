#pragma once
#include "archive_vertex_count_arm.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// A linked draw resolves the outer comparison first. Only on fallthrough
// do we retain this shape, issue the ordinary SMEM read and wait for it.
// The inner SCC0 then resolves that new request in the very same draw.
struct VertexSccWordShape {
    unsigned drain, root, offset;
    size_t next_read;

    static std::optional<VertexSccWordShape> match(const ShaderRecompiler::RdnaProgram& program,
            const ShaderRecompiler::RdnaInstruction& outer, const VertexCountArm& captured, const ScalarMemory& sm,
            std::span<const Read> reads) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        auto move = [](const RdnaInstruction* i) {
            return i && i->op == VMovB32 && i->wordCount == 1 &&
                   i->source0.kind == K::VectorRegister && i->destination.kind == K::VectorRegister &&
                   i->rawWords[0] == (0x7e000300u | i->destination.reg << 17 | i->source0.reg);
        };
        // The captured count may be hundreds of bytes earlier. Require a
        // single entry and only SCC-preserving work from that exact compare.
        if (!captured.compare || captured.op != ScalarCompare::direct_u32_gt_zero ||
            captured.load >= reads.size() || reads[captured.load].predicate ||
            reads[captured.load].offset != 428) return {};
        const auto* count = captured.compare;
        const unsigned count_pc = count->programCounter;
        if (count_pc >= outer.programCounter || count->op != SCmpGtU32 ||
            count->wordCount != 1 || count->source0.kind != K::ScalarRegister ||
            count->rawWords[0] != (0xbf088000u | count->source0.reg)) return {};
        for (const auto& i : program.instructions) {
            if (IsBranchOpcode(i.op) && (i.programCounter < outer.programCounter ||
                i.branchTarget <= i.programCounter)) return {};
            if (i.programCounter <= count_pc || i.programCounter >= outer.programCounter) continue;
            switch (i.op) {
            case SWaitcnt: case BufferLoadFormatXyz: case BufferLoadFormatXyzw:
            case VAddF32: case VMulF32: case VMacF32: case VMadF32:
            case VAddNcU32: case VLshlAddU32: case VMovB32: break;
            default: return {};
            }
        }
        const unsigned pc = outer.programCounter+8, join = outer.branchTarget;
        if (outer.op != SCbranchScc0 || outer.wordCount != 1 || join <= pc+8 ||
            !at(join) || !move(at(pc-4))) return {};
        const auto* load = at(pc);
        if (!load || load->op != SBufferLoadDword || load->wordCount != 2 ||
            load->dataDwordCount != 1 || load->destination.kind != K::VccLo ||
            load->source0.kind != K::ScalarRegister) return {};
        const unsigned base = load->source0.reg;
        if (base < 8 || base % 4 || !sm.direct(base,4) || base-8 == reads[captured.load].sgpr ||
            load->rawWords[0] != (0xf4201a80u | (base >> 1)) ||
            (load->rawWords[1] & 0xfff00003u) != 0xfa000000u ||
            load->memoryOffset != (load->rawWords[1] & 0xfffffu)) return {};

        unsigned wait = pc+8;
        while (wait < join && move(at(wait))) wait += 4;
        if (wait >= join || join-wait <= 12) return {};
        const auto* drain = at(wait);
        const auto* cmp = at(wait+4);
        const auto* branch = at(wait+8);
        if (!drain || drain->op != SWaitcnt || drain->wordCount != 1 || drain->rawWords[0] != 0xbf8cc07fu ||
            !cmp || cmp->wordCount != 1 ||
            !((load->memoryOffset == 24 && cmp->op == SCmpGtU32 && cmp->rawWords[0] == 0xbf08806au &&
               cmp->source0.kind == K::VccLo && cmp->source1.kind == K::IntegerInlineConstant && !cmp->source1.value) ||
              (!load->memoryOffset && cmp->op == SCmpLgU32 && cmp->rawWords[0] == 0xbf076a80u &&
               cmp->source1.kind == K::VccLo && cmp->source0.kind == K::IntegerInlineConstant && !cmp->source0.value)) ||
            !branch || branch->op != SCbranchScc0 || branch->wordCount != 1 ||
            branch->branchTarget <= wait+12 || branch->branchTarget >= join || !at(branch->branchTarget))
            return {};
        // Exactly two exits. The inner skip lands on the matrix path,
        // never past it. A selected body still uses normal scoreboards.
        const auto* inner_join = at(branch->branchTarget);
        const bool gt = cmp->op == SCmpGtU32;
        if (gt ? inner_join->op != SBufferLoadDwordx16 :
            (inner_join->op != VMacF32 || !at(branch->branchTarget+4) ||
             at(branch->branchTarget+4)->op != SBufferLoadDwordx4)) return {};
        bool formatted = false, scalar_pending = false, vector_pending = false;
        const RdnaInstruction* matrix = nullptr;
        const auto* end = at(join);
        if (end-inner_join < 14) return {};
        std::bitset<16> used;
        for (const auto& i : program.instructions) {
            if (i.programCounter <= branch->programCounter || i.programCounter >= join) continue;
            const bool inner = i.programCounter < branch->branchTarget;
            if (&i == inner_join && (scalar_pending || vector_pending)) return {};
            // Require the last twelve operations to consume all four
            // rows of the last retired matrix before the outer join.
            if (&i >= end-12) {
                if (!matrix || scalar_pending || (i.op != VMadF32 && i.op != VMacF32)) return {};
                const unsigned dst = matrix->destination.reg;
                for (const auto& src : {i.source0,i.source1,i.source2})
                    if (src.kind == K::ScalarRegister && src.reg >= dst && src.reg < dst+16)
                        used.set(src.reg-dst);
            }
            switch (i.op) {
            case BufferLoadFormatXyzw:
                if (!inner) return {};
                formatted = vector_pending = true;
                break;
            case SBufferLoadDwordx4:
                if (inner != gt || matrix) return {};
                scalar_pending = true;
                break;
            case SBufferLoadDwordx16:
                if (inner || i.destination.kind != K::ScalarRegister ||
                    i.dataDwordCount != 16) return {};
                matrix = &i;
                scalar_pending = true;
                break;
            case SWaitcnt:
                if (!(i.rawWords[0] & 0x3f00u)) scalar_pending = false;
                if (!(i.rawWords[0] & 0xc00fu)) vector_pending = false;
                break;
            case VMadF32: case VMacF32:
                break;
            case VMulF32: case VAddNcU32: case VLshlAddU32:
                if (!inner) return {};
                break;
            case VAddF32:
                if (inner) return {};
                break;
            default: return {};
            }
        }
        if (!formatted || scalar_pending || vector_pending || !used.all()) return {};
        return VertexSccWordShape{wait,base-8,load->memoryOffset,reads.size()};
    }

    // Only the fresh VCC_LO destination may supply the second decision.
    // The inner comparison is either unsigned > 0 or integer 0 != word.
    bool decide(unsigned pc, const ScalarMemory& sm, std::span<Read> reads, const auto& draw) const {
        if (pc != drain+8 || reads.size() != next_read+1 ||
            sm.retired_count_load(106) != next_read) throw ScalarMemory::DataflowError();
        const auto& r = reads.back();
        constexpr auto op = ScalarCompare::direct_u32_gt_zero;
        if (!predicate_source(r,reads.first(next_read),op,0) || r.predicate ||
            r.sgpr != root || r.offset != offset) throw ScalarMemory::DataflowError();
        return VertexCountArm{.op=op,.load=unsigned(next_read)}.decide(reads,draw);
    }
};
}
