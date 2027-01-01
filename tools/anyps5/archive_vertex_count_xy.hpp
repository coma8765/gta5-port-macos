#pragma once
#include "archive_vertex_count_arm.hpp"

namespace archive_graphics {
// A direct unsigned count selects one complete, forward-only XY arm.
// Keep the chosen edge in ordinary straight-line lowering. In particular
// the computed view can still be pending when the common suffix begins.
struct VertexCountXy {
    using I = ShaderRecompiler::RdnaInstruction;
    const I* jump{};

    static const I* shape(const ShaderRecompiler::RdnaProgram& program, const I& cmp,
                          const I& branch, const auto& vm) {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        auto one = [&](unsigned pc, unsigned word) {
            const auto* i = at(pc);
            return i && i->wordCount == 1 && i->rawWords[0] == word;
        };
        const auto pc = branch.programCounter, alt = branch.branchTarget;
        if (branch.op != SCbranchScc0 || branch.wordCount != 1 || alt <= pc+4 ||
            cmp.op != SCmpGtU32 || cmp.programCounter >= pc) return nullptr;
        const auto* exit = at(alt-4);
        if (!exit || exit->op != SBranch || exit->wordCount != 1 ||
            exit->branchTarget <= alt || !at(exit->branchTarget)) return nullptr;
        const auto join = exit->branchTarget;
        const unsigned reg = cmp.source0.reg;
        const bool outstanding = reg == 4;
        if ((reg != 6 && !outstanding) || !one(cmp.programCounter,0xbf088000u | reg) ||
            !one(pc+4,outstanding ? 0x7e100c04u : 0x7e000c06u)) return nullptr;

        // Preserve SCC and the count definition from the captured compare.
        const auto* wide = at(cmp.programCounter+4);
        if (!wide || wide->op != BufferLoadFormatXyzw || wide->wordCount != 2 ||
            wide->rawWords[0] != 0xe00c2000u ||
            wide->rawWords[1] != (outstanding ? 0x06000000u : 0x05000900u)) return nullptr;
        constexpr unsigned vm0 = 0xbf8c3f70u, lgkm0 = 0xbf8cc07fu;
        if (outstanding) {
            if (cmp.programCounter+12 != pc || vm.issued != vm.retired+1 ||
                !one(pc+8,0x92009788u) || !one(pc+16,vm0) || !one(alt+44,vm0)) return nullptr;
            for (unsigned r = 0; r < vm.pending.size(); ++r)
                if (vm.pending[r] != (r < 4 ? vm.issued : 0)) return nullptr;
        } else {
            if (vm.issued != vm.retired || !one(cmp.programCounter+12,vm0) ||
                cmp.programCounter+16 > pc) return nullptr;
            for (auto p = cmp.programCounter+16; p < pc;) {
                const auto* i = at(p);
                if (!i || !i->wordCount || i->destination.kind != K::VectorRegister ||
                    (i->op != VMulF32 && i->op != VBfiB32 && i->op != VTruncF32)) return nullptr;
                p += i->wordCount*4;
            }
        }

        // The direct issue aliases its index. Both arms must have exactly
        // one XY. Never follow an extra branch or bypass an EXEC restore.
        auto edge = [&](unsigned start, unsigned end, bool direct) {
            const bool across = !direct && outstanding;
            const unsigned tail = across ? 8 : 36;
            if (end-start < tail) return false;
            const auto xy = end-tail;
            const auto* load = at(xy);
            if (!load || xy < start || load->op != BufferLoadFormatXy ||
                load->wordCount != 2 || load->rawWords[0] != 0xe0042000u ||
                (!across && !one(xy+8,vm0))) return false;
            if (!across) {
                auto op = [&](unsigned delta, RdnaOpcode expected) {
                    const auto* i = at(xy+delta);
                    return i && i->op == expected;
                };
                if (!op(12,VSubF32) || !op(16,VSubF32) ||
                    !op(20,VCndmaskB32) || !op(28,VCndmaskB32)) return false;
            }
            if (direct) {
                const auto* add = at(xy-4);
                // Check encoding only. Descriptor ownership and extent are
                // established by normal lowering only if this edge executes.
                if (load->rawWords[1] != (outstanding ? 0x80020303u : 0x80020000u) ||
                    load->source0.reg != load->destination.reg || !add || add->op != VAddNcU32 ||
                    add->destination.reg != load->source0.reg) return false;
            } else if (load->rawWords[1] != (across ? 0x05000303u : 0x09000400u)) return false;

            unsigned scalar = 0;
            unsigned table_base = 0;
            bool pending = false;
            for (auto p = start; p < end;) {
                const auto* i = at(p);
                if (!i || !i->wordCount || !i->unsupportedReason.empty()) return false;
                const auto next = p+4*i->wordCount;
                if (next <= p || next > end) return false;
                if (i->family == F::SMEM) {
                    const auto expected = direct ? SBufferLoadDwordx2 : scalar ? SLoadDwordx4 : SLoadDword;
                    if (pending || p >= xy || i->op != expected || i->wordCount != 2) return false;
                    if (direct && ((i->rawWords[0] != 0xf4241a8cu &&
                                    (!outstanding || i->rawWords[0] != 0xf4241a8eu)) ||
                        i->destination.kind != K::VccLo ||
                        i->rawWords[1] != 0xfa000050u)) return false;
                    if (!direct && !scalar) {
                        table_base = i->rawWords[0] & 63;
                        if ((table_base != 15 && (!outstanding || table_base != 17)) ||
                            i->rawWords[0] != ((outstanding ? 0xf4000100u : 0xf4000200u) | table_base))
                            return false;
                    }
                    if (!direct && scalar && i->rawWords[0] != (0xf4080000u | (table_base-1)))
                        return false;
                    if (!direct && (i->rawWords[1] != (scalar ? 0xd4000000u : 0xfa000010u) ||
                        (scalar && i->destination.reg != 0))) return false;
                    ++scalar;
                    pending = true;
                } else if (i->op == SWaitcnt) {
                    if (i->rawWords[0] == lgkm0 && pending) pending = false;
                    else if (i->rawWords[0] != vm0) return false;
                } else if (i == load) {
                    if (pending) return false;
                } else if (i->family != F::VOP1 && i->family != F::VOP2 && i->family != F::VOP3 &&
                           i->family != F::VOPC && i->op != SBfmB32 && i->op != SBfeU32 &&
                           i->op != SAndB32 && i->op != SCmpEqU32 && i->op != SCselectB64 &&
                           i->op != SLshlB32 && i->op != SOrB32 && i->op != SLshl4AddU32 &&
                           i->op != SBfeU64 && i->op != SCselectB32) return false;
                p = next;
            }
            return !pending && scalar == (direct ? 1u : 2u);
        };
        return edge(pc+4,alt-4,true) && edge(alt,join,false) ? exit : nullptr;
    }

    bool select(const ShaderRecompiler::RdnaProgram& program, const I& branch, const VertexCountArm& count,
                const ScalarMemory& sm, const auto& vm, std::span<Read> reads,
                const auto& draw, unsigned& skip_until) {
        if (jump || !draw.linked_pairs() || !count.compare || count.load >= reads.size()) return false;
        const auto& r = reads[count.load];
        if (!r.prefix() || r.sgpr != 4 || r.bytes != 4 || r.offset || r.predicate) return false;
        // The compare captured this mandatory buffer DWORD through VertexCountArm.
        // Recheck that the conversion still sees the identical retired word.
        const auto reg = count.compare->source0.reg;
        if ((reg != 4 && reg != 6) ||
            count.op != ScalarCompare::direct_u32_gt_zero ||
            sm.retired_count_load(reg) != count.load) return false;
        const auto* exit = shape(program,*count.compare,branch,vm);
        if (!exit) return false;
        if (count.decide(reads,draw)) jump = exit;
        else skip_until = branch.branchTarget;
        return true;
    }

    bool finish(const I& i, unsigned& skip_until) {
        if (&i != jump) return false;
        skip_until = i.branchTarget;
        jump = nullptr;
        return true;
    }
};
}
