#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// Preserve the retired load at SCMP, not the comparison register. In
// particular VCC_LO can become a lane predicate before S_CBRANCH_SCC0.
struct VertexCountArm {
    using Inst = ShaderRecompiler::RdnaInstruction;
    using K = ShaderRecompiler::RdnaOperandKind;
    using F = ShaderRecompiler::RdnaInstructionFamily;
    ScalarCompare op{};
    const Inst* compare{};
    unsigned load{};

    void capture(const Inst& i, const ScalarMemory& sm, std::span<const Read> reads,
                 std::span<const unsigned> mandatory, const auto& words) {
        compare = nullptr;
        const unsigned reg = i.rawWords[0] & 255;
        if (i.op != ShaderRecompiler::RdnaOpcode::SCmpGtU32 || i.wordCount != 1 ||
            i.rawWords[0] != (0xbf088000u | reg) ||
            (reg == 106 ? i.source0.kind != K::VccLo :
             i.source0.kind != K::ScalarRegister || i.source0.reg != reg) ||
            i.source1.kind != K::IntegerInlineConstant || i.source1.value) return;
        const auto source = sm.retired_count_load(reg);
        if (!source || *source >= reads.size() || !words[reg].empty()) return;
        const unsigned n = *source;
        op = reads[n].prefix() ? ScalarCompare::direct_u32_gt_zero : ScalarCompare::u32_gt_zero;
        if (!predicate_source(reads[n],reads.first(n),op,0) ||
            std::ranges::find(mandatory,n) == mandatory.end() ||
            (reads[n].parent >= 0 &&
             std::ranges::find(mandatory,unsigned(reads[n].parent)) == mandatory.end())) return;
        compare = &i;
        load = n;
    }

    // resolve_word addresses the logical DWORD inside a direct prefix.
    // bind rechecks that same DWORD before any selected request, even
    // when the x16 has since overwritten the comparison register.
    bool decide(std::span<Read> reads, const auto& draw) const {
        draw.check_pair_program();
        const auto prior = reads.first(load+1);
        const auto buffers = archive_graphics::bind(prior,draw.users,draw.memory);
        const ScalarOffset word{{{ScalarOffset::loaded,load,0}}};
        const bool active = resolve_word(word,prior,buffers,draw.users) != 0;
        reads[load].predicate = ScalarPredicate{op,0,active};
        return active;
    }

    // The direct case is one matrix load, LGKM(0) and four columns of
    // MAD/MAC. Check the whole interval on both outcomes. No nested exits,
    // scalar effects after the drain or alternate joins are admitted.
    bool direct_arm(std::span<const Inst> arm, unsigned target, const ScalarMemory& sm,
                    std::span<const Read> reads, std::span<const unsigned> mandatory) const {
        using enum ShaderRecompiler::RdnaOpcode;
        if (arm.size() < 15 || arm[14].programCounter != target) return false;
        const auto& matrix = arm[0];
        const unsigned base = matrix.source0.reg, dst = matrix.destination.reg;
        if (matrix.op != SBufferLoadDwordx16 || matrix.wordCount != 2 ||
            matrix.source0.kind != K::ScalarRegister || base%4 || !sm.direct(base,4) ||
            base-8 == reads[load].sgpr || matrix.destination.kind != K::ScalarRegister ||
            dst%4 || dst+16 > 106 || (dst < base+4 && base < dst+16) ||
            matrix.rawWords[0] != (0xf4300000u | dst << 6 | base >> 1) ||
            (matrix.rawWords[1] & 0xfff00003u) != 0xfa000000u ||
            arm[1].op != SWaitcnt || arm[1].wordCount != 1 ||
            arm[1].rawWords[0] != 0xbf8cc07fu) return false;

        // Leave covered loads to VertexSccWide. A shorter prefix proves
        // only the descriptor origin, never the conditional bytes.
        bool prior = false;
        for (unsigned n : mandatory) {
            const auto& r = reads[n];
            if (!r.prefix() || r.sgpr != base-8) continue;
            if (r.offset+r.bytes >= matrix.memoryOffset+64) return false;
            prior = true;
        }
        std::bitset<16> used;
        for (const auto& i : arm.subspan(2,12)) {
            if (i.destination.kind != K::VectorRegister ||
                (i.op != VMadF32 && i.op != VMacF32)) return false;
            for (const auto& src : {i.source0,i.source1,i.source2})
                if (src.kind == K::ScalarRegister && src.reg >= dst && src.reg < dst+16)
                    used.set(src.reg-dst);
        }
        return prior && used.all();
    }

    // A direct matrix or a descriptor reload followed by the indirect arm.
    // Selected loads still use normal SMEM issue, readiness and binding.
    std::optional<bool> select(std::span<const Inst> program, const Inst& branch,
                               const ScalarMemory& sm, std::span<Read> reads,
                               std::span<const unsigned> mandatory, const auto& draw) const {
        using enum ShaderRecompiler::RdnaOpcode;
        if (!compare || branch.wordCount != 1 || branch.op != SCbranchScc0 ||
            compare >= &branch || reads[load].predicate) return {};
        const bool direct = op == ScalarCompare::direct_u32_gt_zero;
        for (auto i = compare+1; i != &branch; ++i) {
            if (direct) {
                if (i->op == SWaitcnt && i->rawWords[0] == 0xbf8c3f70u) continue;
                if (i->destination.kind != K::VectorRegister) return {};
                if (i->op == BufferLoadFormatXyz) continue;
            }
            if (!direct && (i->op == SWaitcnt || i->op == SBufferLoadDwordx16 ||
                            i->op == VCmpLtF32 || i->op == VCmpGtF32)) continue;
            if (i->destination.kind != K::VectorRegister ||
                (i->family != F::VOP1 && i->family != F::VOP2 &&
                 i->family != F::VOP3 && i->op != ImageSample)) return {};
        }
        auto arm = program.subspan(&branch-program.data()+1);
        if (direct) {
            if (!direct_arm(arm,branch.branchTarget,sm,reads,mandatory)) return {};
            return decide(reads,draw);
        }
        if (arm.size() < 6) return {};
        const auto& raw = arm.front();
        const unsigned base = raw.source0.reg, dst = raw.destination.reg;
        const auto& count = reads[load];
        if (raw.op != SLoadDwordx4 || raw.source0.kind != K::ScalarRegister ||
            base != count.sgpr+8 || !sm.direct(base,2) || raw.destination.kind != K::ScalarRegister ||
            dst%4 || dst+4 > 106 || raw.wordCount != 2 ||
            raw.rawWords[0] != (0xf4080000u | dst << 6 | base >> 1) ||
            (raw.rawWords[1] & 0xfff00003u) != 0xfa000000u) return {};
        if (!std::ranges::any_of(mandatory,[&](unsigned n) {
            const auto& r = reads[n];
            return r.raw && r.parent == -1 && !r.program && !r.soffset &&
                   r.sgpr == count.sgpr && r.offset == raw.memoryOffset && r.bytes == 16;
        })) return {};
        auto wait = [](const Inst& i) {
            return i.op == SWaitcnt && i.wordCount == 1 && i.rawWords[0] == 0xbf8cc07fu;
        };
        auto child = [&](const Inst& i, bool wide) {
            const unsigned out = i.destination.reg, width = wide ? 16 : 4;
            return i.op == (wide ? SBufferLoadDwordx16 : SBufferLoadDwordx4) &&
                   i.source0.kind == K::ScalarRegister && i.source0.reg == dst &&
                   i.destination.kind == K::ScalarRegister && !(out%4) && out+width <= 106 &&
                   (out+width <= dst || dst+4 <= out) && i.wordCount == 2 &&
                   i.rawWords[0] == ((wide ? 0xf4300000u : 0xf4280000u) | out << 6 | dst >> 1) &&
                   (i.rawWords[1] & 0xfff00003u) == 0xfa000000u;
        };
        const unsigned wide = child(arm[2],false) ? 3 : 2;
        if (!wait(arm[1]) || !child(arm[wide],true) || !wait(arm[wide+1])) return {};
        unsigned n = wide+2;
        if (arm[n].programCounter >= branch.branchTarget) return {};
        for (; n < arm.size() && arm[n].programCounter < branch.branchTarget; ++n) {
            const auto& i = arm[n];
            if (i.destination.kind != K::VectorRegister ||
                (i.op != VAddF32 && i.op != VMadF32 && i.op != VMacF32)) return {};
        }
        if (n == arm.size() || arm[n].programCounter != branch.branchTarget) return {};

        return decide(reads,draw);
    }
};
}
