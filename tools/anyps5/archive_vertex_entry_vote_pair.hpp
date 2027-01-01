#pragma once
#include "archive_vertex_vcc_read.hpp"

namespace archive_graphics {
struct VertexEntryVotePair {
    using I = ShaderRecompiler::RdnaInstruction;
    const ShaderRecompiler::RdnaProgram& program;

    bool exact(unsigned pc, unsigned first, unsigned second = 0) const {
        const auto* i = ShaderRecompiler::FindInstructionAtProgramCounter(program,pc);
        return i && i->wordCount == (second ? 2 : 1) && i->rawWords[0] == first &&
               (!second || i->rawWords[1] == second);
    }

    // No implicit control transfer, EXEC change or scalar definition.
    bool vectors(unsigned start, unsigned end, bool comparisons = false) const {
        using namespace ShaderRecompiler;
        using enum RdnaOpcode;
        for (auto pc = start; pc < end;) {
            const auto* i = FindInstructionAtProgramCounter(program,pc);
            if (!i || !i->wordCount || !i->unsupportedReason.empty()) return false;
            if (comparisons && i->op == VCmpGtF32) {
                if (i->destination.kind != RdnaOperandKind::ScalarRegister ||
                    (i->destination.reg != 0 && i->destination.reg != 2)) return false;
            } else if (i->destination.kind != RdnaOperandKind::VectorRegister ||
                       (i->family != RdnaInstructionFamily::VOP1 &&
                        i->family != RdnaInstructionFamily::VOP2 &&
                        i->family != RdnaInstructionFamily::VOP3)) return false;
            pc += 4*i->wordCount;
            if (pc > end) return false;
        }
        return true;
    }

    // The private LGKM(0) makes VCC available inside EXEC only. Leave the
    // common x4 pending until the post-restore drain on both paths. The
    // ordinary required_prefix check still has to see the later x2 issue.
    bool exec(const I& load, unsigned restore, unsigned target, const ScalarMemory& sm, const auto& vm,
              std::span<const Read> reads, std::span<const unsigned> mandatory) const {
        const auto p = load.programCounter;
        if (p < 116 || restore != 4 || target != p+92 || reads.empty() || mandatory.empty() ||
            mandatory.back() != reads.size()-1 || !sm.direct(24,4)) return false;
        // The earlier formatted XY may still be outstanding. No VM issue
        // or retirement occurs inside this guard. Keep its destinations live.
        if (vm.issued != vm.retired) {
            if (vm.issued != vm.retired+1) return false;
            for (unsigned n = 0; n < vm.pending.size(); ++n)
                if (vm.pending[n] != ((n == 16 || n == 17) ? vm.issued : 0)) return false;
        }
        const auto& prior = reads.back();
        if (!prior.prefix() || prior.sgpr != 16 || prior.offset != 0x6d0 || prior.bytes != 16 ||
            sm.pending_words() != std::bitset<108>(0xf0000000u)) return false;
        return exact(p-116,0xf428070c,0xfa0006d0) && vectors(p-108,p-16) &&
               exact(p-16,0x7c020480) && exact(p-12,0xbe84246a) &&
               exact(p-8,0xbf880018) && exact(p-4,0x20020480) &&
               exact(p,0xf4241a8c,0xfa0006e0) && vectors(p+8,p+36) &&
               exact(p+36,0xbf8cc07f) && vectors(p+40,p+92) &&
               exact(p+92,0xbefe0404) && exact(p+96,0xbe8603ff,0x3c23d70a) &&
               vectors(p+104,p+120) && exact(p+120,0xf424050c,0xfa0006e8) &&
               exact(p+128,0xbf8cc07f);
    }

    // Full EXEC, uniform VCC. The source is the low float of the earlier
    // pair, not a test of either word in the conditional payload.
    std::optional<bool> vote(const I& branch, int gt, const ScalarMemory& sm,
            std::span<Read> reads, std::span<const unsigned> mandatory, const auto& draw) const {
        const auto p = branch.programCounter+4;
        if (p < 156 || gt < vertex_direct_vcc || !draw.linked_pairs()) return {};
        const unsigned n = gt & ~vertex_direct_vcc;
        if (n >= reads.size() || mandatory.empty() || mandatory.back() != n) return {};
        auto& r = reads[n];
        const unsigned base = r.sgpr+8;
        // After the EXEC restore the mandatory x2 goes to s20:21.
        // Its immediate drain retires the earlier x4 even on the bypass.
        const bool restored = base == 24 && exact(p-156,0xf424050c,0xfa0006e8);
        const unsigned reg = restored ? 20 : 16;
        if (!ScalarFloatSource::direct_pair(r) || r.offset != 0x6e8 ||
            (base != 24 && base != 28) || !sm.direct(base,4) ||
            !exact(p-120,0x7c0900f9,0x86860000u | reg) ||
            sm.value(reg) != ScalarOffset{{{ScalarOffset::loaded,n,0}}}) return {};
        const auto join = branch.branchTarget;
        if (restored) {
            // Only the explicit s4:5 and s6:7 votes may interrupt the
            // vector work. Neither defines VCC or changes EXEC.
            if (join != p+164 || p < 184 || !exact(p-184,0xbefe0404) ||
                !exact(p-180,0xbe8603ff,0x3c23d70a) || !vectors(p-172,p-156) ||
                !exact(p-148,0xbf8cc07f) || !vectors(p-144,p-120) ||
                !vectors(p-112,p-88) || !exact(p-88,0x7c080cf9,0x86268408) ||
                !vectors(p-80,p-52) || !exact(p-52,0x7c080cf9,0x86268607) ||
                !vectors(p-44,p-4)) return {};
        } else if ((join != p+164 && !(base == 24 && join == p+172)) ||
                   !exact(p-156,0xf4240400 | (base>>1),0xfa0006e8) ||
                   !vectors(p-148,p-124) || !exact(p-124,0xbf8cc07f) ||
                   !vectors(p-112,p-4,true)) return {};
        if (!exact(p-4,join == p+164 ? 0xbf860029 : 0xbf86002b) ||
            !exact(p,0xf4241a80 | (base>>1),0xfa000710) ||
            !exact(p+8,(restored ? 0xf4280100u : 0xf4280000u) | (base>>1),0xfa000720) ||
            !exact(p+16,0xbf8cc07f) || !exact(p+124,0xbf8c3f70)) return {};
        // The only non-ALU work after LGKM is the two samples and VM drain.
        for (unsigned delta : {108u,116u}) {
            const auto* i = ShaderRecompiler::FindInstructionAtProgramCounter(program,p+delta);
            if (!i || i->op != ShaderRecompiler::RdnaOpcode::ImageSample || i->wordCount != 2)
                return {};
        }
        if (!vectors(p+20,p+108) || !vectors(p+128,join)) return {};
        draw.check_pair_program();
        const auto prior = reads.first(n+1);
        const auto bound = archive_graphics::bind(prior,draw.users,draw.memory);
        const auto bits = resolve_word(sm.value(reg),prior,bound,draw.users);
        const bool active = compare_scalar_f32(ScalarCompare::src_gt_zero,bits);
        ScalarPredicate pred{ScalarCompare::entry_pair_gt_zero,0,active};
        std::copy_n(draw.users.begin()+r.sgpr,4,pred.entry.begin());
        r.predicate = pred;
        return active;
    }
};
}
