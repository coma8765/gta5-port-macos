#pragma once
#include "archive_exec_compare.hpp"
#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// A terminal SCC0 skip can replace a whole wave with an empty export.
// For a pure live path, keep helper computations intact and apply the
// per-fragment coverage bit only at the first export.
struct PixelCoverage {
    // A comparison consuming the original save requires a complete
    // image arm whose original coverage is restored before a full wait.
    static unsigned image_arm(const ShaderRecompiler::RdnaProgram& program,
                              const ShaderRecompiler::RdnaInstruction& i, unsigned saved, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        require(i.family == RdnaInstructionFamily::VOPC && i.opcodeId == 0x1e &&
                i.destination.kind == RdnaOperandKind::ExecLo && i.wordCount == 2 &&
                (i.rawWords[0] & 511u) == 249 && (i.rawWords[1] & 0x7fffff00u) == 0x06060000u);
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto* branch = at(i.programCounter+8);
        require(branch && branch->op == O::SCbranchExecz && branch->wordCount == 1 &&
                branch->unsupportedReason.empty());
        unsigned pc = i.programCounter+12;
        const auto* load = at(pc);
        while (load && load->op == O::VMovB32 && pc < branch->branchTarget) {
            require(load->wordCount == 1);
            pc += 4;
            load = at(pc);
        }
        require(load && load->op == O::ImageLoad && load->wordCount == 2 &&
                pc+8 == branch->branchTarget);
        const auto* restore = at(pc+8);
        const auto* wait = at(pc+12);
        require(restore && restore->rawWords[0] == (0xbefe0400u | saved) &&
                wait && wait->rawWords[0] == 0xbf8c3f70u);
        return pc+8;
    }

    unsigned empty{}, pair = PixelPredicates::none;
    unsigned exact_start{}, immediate_restore{};
    std::string keep;
    bool restored{}, arm_filter{}, scalar_filter{}, second_quad_filter{};
    bool guarded_compare{}, packed_filter{}, depth_only{};
    unsigned bound_sample_pc{};

    // Limit scalar specialization to straight-line setup of an implicit
    // sample. The live path still validates every instruction and wait.
    unsigned first_sample(const ShaderRecompiler::RdnaProgram& program, unsigned start) const {
        using O = ShaderRecompiler::RdnaOpcode;
        for (const auto& op : program.instructions) {
            if (op.programCounter < start) continue;
            if (op.programCounter >= empty) break;
            if (op.op == O::ImageSample && op.imageDimension == ShaderRecompiler::RdnaImageDimension::Dim2D)
                return op.programCounter;
            if (op.op != O::SLoadDwordx8 && op.op != O::SLoadDwordx4 && op.op != O::SWaitcnt &&
                op.op != O::VInterpP1F32 && op.op != O::VInterpP2F32) break;
        }
        return 0;
    }

    using Activity = PixelPredicates::Activity;
    Activity wave = Activity::unresolved;

    // A live SCC1 edge says nothing about whether the host may bind a
    // resource eagerly. Accumulate facts about original covered lanes,
    // never the helpers introduced by WQM. A symbolic uniform comparison
    // still has two possible outcomes at bind time.
    void filter_wave(const PixelMask& rejected) {
        if (!second_quad_filter) wave = Activity::active;
        if (rejected.uniform && rejected.bit == "true") wave = Activity::inactive;
        else if (wave != Activity::inactive && (!rejected.uniform || rejected.bit != "false"))
            wave = Activity::unresolved;
    }

    // Each empty edge has a checked disabled export. When no lane can
    // survive, skip the dead body but retain the exact restore and single
    // export for ABI validation. The combined keep bit discards every lane.
    unsigned live_start(const ShaderRecompiler::RdnaProgram& program, unsigned start) const {
        using namespace ShaderRecompiler;
        // Leave a transition out of WQM to the ordinary EXEC restore.
        // The caller only shortens the skip with both queues drained.
        if (immediate_restore) return immediate_restore;
        if (wave != Activity::inactive || empty - start < 16) return start;
        const auto* restore = FindInstructionAtProgramCounter(program,empty-16);
        const auto* exp = FindInstructionAtProgramCounter(program,empty-12);
        if (restore && restore->rawWords[0] == (0xbefe0400u | pair) &&
            exp && exp->op == RdnaOpcode::Exp && exp->wordCount == 2)
            return restore->programCounter;
        return start;
    }

    // Both terminal forms use an unmodified DWORD comparison against
    // a fresh literal. Excluding zero and subnormal limits makes the
    // result independent of FP32 input flush, even for a subnormal VGPR.
    static bool literal_lt(const ShaderRecompiler::RdnaProgram& program, unsigned pc) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        if (pc < 8) return false;
        const auto* cmp = FindInstructionAtProgramCounter(program,pc);
        const auto* limit = FindInstructionAtProgramCounter(program,pc-8);
        if (!cmp || cmp->op != O::VCmpxLtF32 || cmp->family != F::VOPC || cmp->opcodeId != 0x11 ||
            cmp->wordCount != 2 || cmp->destination.kind != K::ExecLo || cmp->destination2.kind != K::Unknown ||
            cmp->source0.kind != K::VectorRegister || cmp->source1.kind != K::ScalarRegister ||
            cmp->rawWords[0] != (0x7c2200f9u | (cmp->source1.reg << 9)) ||
            cmp->rawWords[1] != (0x86060000u | cmp->source0.reg) ||
            !limit || limit->op != O::SMovB32 || limit->wordCount != 2 || limit->source0.kind != K::LiteralConstant ||
            limit->destination.kind != K::ScalarRegister || limit->destination.reg != cmp->source1.reg ||
            !(limit->source0.value & 0x7f800000u)) return false;

        // Keep the prefix straight-line. CMPX already requires a drained
        // vector queue. Require all earlier scalar issues to have retired too.
        bool pending = false;
        for (const auto& op : program.instructions) {
            if (op.programCounter >= pc) break;
            if (op.family == F::SOPP && op.op != O::SWaitcnt && op.op != O::SInstPrefetch &&
                op.op != O::SNop) return false;
            if (op.family == F::SMEM) pending = true;
            if (op.op == O::SWaitcnt && !(op.rawWords[0] & 0x3f00u)) pending = false;
        }
        return !pending;
    }

    // CMPX selects lanes of the expanded quad. An EXECZ bypass leaves
    // original coverage C intact. Otherwise SCC0 tests C & ~EXEC, which
    // can be empty even with surviving helpers. Only covered lanes can
    // export, so their own comparison bit suffices after the two restores.
    static bool packed_arm(const ShaderRecompiler::RdnaProgram& program,
                           const PixelPredicates::Region& arm, unsigned saved, unsigned pc) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        auto at = [&](unsigned pos) { return FindInstructionAtProgramCounter(program,pos); };
        // comparison_arm checked EXECZ and its exact restore. The region
        // protects both words of that copy while pred.saved protects C.
        if (arm.alternate || arm.restore_pc || arm.restore == saved ||
            arm.start+12 != pc || arm.target != pc+8 || !literal_lt(program,arm.start)) return false;

        // Only two lane-local RTZ packs may run on the restored quad.
        // Each can overwrite its own input. The second must still read
        // the pre-pack channels and both definitions must reach EXP.
        auto pack = [](const RdnaInstruction* op) {
            return op && op->op == O::VCvtPkrtzF16F32 && op->family == F::VOP2 &&
                op->wordCount == 1 && op->source0.kind == K::VectorRegister &&
                op->source1.kind == K::VectorRegister && op->destination.kind == K::VectorRegister;
        };
        const auto* xy = at(pc+12);
        const auto* zw = at(pc+16);
        const auto* restore = at(pc+20);
        const auto* live = at(pc+24);
        const auto* disabled = at(pc+40);
        if (!pack(xy) || !pack(zw) || xy->destination.reg == zw->destination.reg ||
            xy->destination.reg == zw->source0.reg || xy->destination.reg == zw->source1.reg)
            return false;
        return restore && restore->rawWords[0] == (0xbefe0400u | saved) &&
            live && live->op == O::Exp && (live->rawWords[0] & ~0x70u) == 0xf8001c0fu &&
            live->rawWords[1] == (xy->destination.reg | (zw->destination.reg << 8)) &&
            disabled && disabled->rawWords[0] == (live->rawWords[0] & ~15u);
    }

    static bool disabled_exit(const ShaderRecompiler::RdnaProgram& program, unsigned target) {
        using O = ShaderRecompiler::RdnaOpcode;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto* done = at(target-4);
        const auto* clear = at(target);
        const auto* exp = at(target+4);
        const auto* end = at(target+12);
        return program.instructions.back().programCounter == target+12 &&
            done && done->op == O::SEndpgm && clear && clear->rawWords[0] == 0xbefe0480u &&
            exp && exp->op == O::Exp && exp->wordCount == 2 && exp->unsupportedReason.empty() &&
            !exp->exportEnableMask && exp->exportValidMask && exp->exportIsLast && !exp->rawWords[1] &&
            end && end->rawWords[0] == 0xbf810000u;
    }

    // Exact entry EXEC is C. The preceding comparison reads its operands
    // before replacing VCC with R. S_ANDN2 then writes C & ~R to VCC and
    // sets SCC iff that pair is nonzero. The checked restore installs the
    // pair immediately before MRTZ.X. On SCC0 disabled_exit exports nothing.
    static bool terminal_depth(const ShaderRecompiler::RdnaProgram& program,
                               const ShaderRecompiler::RdnaInstruction& mask,
                               const ShaderRecompiler::RdnaInstruction& live) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        using F = RdnaInstructionFamily;
        const auto* end = FindInstructionAtProgramCounter(program,live.programCounter+8);
        if (mask.rawWords[0] != 0x8aea6a7eu || live.op != O::Exp || live.wordCount != 2 ||
            live.rawWords[0] != 0xf8001881u || live.source0.kind != K::VectorRegister ||
            live.rawWords[1] != live.source0.reg || !live.unsupportedReason.empty() ||
            !end || end->rawWords[0] != 0xbf810000u) return false;
        // No other entry to either tail, helper expansion or EXEC change.
        // Ordinary lowering checks all prefix operands and memory reads.
        for (const auto& op : program.instructions) {
            if (op.programCounter >= mask.programCounter-4) break;
            if (op.op == O::SInstPrefetch || op.op == O::SWaitcnt || op.op == O::SNop ||
                op.op == O::SMovB32 || op.family == F::SMEM) continue;
            if (op.family == F::SOP2 && op.destination.kind != K::ExecLo) continue;
            if ((op.family == F::VOP1 || op.family == F::VOP2 || op.family == F::VOP3) &&
                op.destination.kind == K::VectorRegister) continue;
            return false;
        }
        return true;
    }

    // VCC holds the protected pre-WQM coverage C. CMPX writes only EXEC,
    // selecting R from the expanded quad. EXECZ restores C unchanged.
    // Otherwise VCC becomes C & ~R, so SCC0 disables export exactly when
    // no covered lane survives. Both paths export C & ~R, including when
    // only helpers compare true. Neither branch requires a host wave vote.
    void terminal_compare(const ShaderRecompiler::RdnaProgram& program,
                          const ShaderRecompiler::RdnaInstruction& cmp,
                          const PixelPredicates& pred, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        const auto pc = cmp.programCounter;
        require(pred.saved == 106 && !pred.guarded() && !pred.expanding && !exact_writes &&
                literal_lt(program,pc) && comparison_arm(program,cmp,pred.saved,require) == pc+20);
        auto at = [&](unsigned pos) { return FindInstructionAtProgramCounter(program,pos); };
        const auto* remove = at(pc+12);
        const auto* branch = at(pc+16);
        require(remove && remove->op == O::SAndn2B64 && remove->wordCount == 1 &&
                remove->unsupportedReason.empty() && remove->rawWords[0] == 0x8aea7e6au &&
                branch && branch->op == O::SCbranchScc0 && branch->wordCount == 1 &&
                branch->unsupportedReason.empty() && branch->branchTarget == pc+36 &&
                disabled_exit(program,pc+36));
        // Require the same uncompressed color target. PixelExports still
        // validates the live sources, format, attachment and write masks.
        const auto* live = at(pc+24);
        const auto* disabled = at(pc+40);
        require(live && live->op == O::Exp && live->wordCount == 2 &&
                (live->rawWords[0] & ~0x70u) == 0xf800180fu &&
                disabled && disabled->rawWords[0] == (live->rawWords[0] & ~15u));
        empty = branch->branchTarget;
        pair = pred.saved;
        immediate_restore = pc+20;
    }

    bool match(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i,
               const PixelPredicates& pred, bool wqm) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        if (i.op != O::SAndn2B64 || i.wordCount != 1 || !pred.pair(i.destination)) return false;
        const unsigned dst = pred.physical(i.destination);
        const bool saved = dst == pred.saved && pred.pair(i.source0) && pred.physical(i.source0) == dst;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto* cmp = i.programCounter >= 4 ? at(i.programCounter-4) : nullptr;
        const bool fresh = i.source1.kind == K::VccLo && cmp && cmp->wordCount == 1 &&
            cmp->family == RdnaInstructionFamily::VOPC && cmp->destination.kind == K::VccLo &&
            (cmp->op == O::VCmpGtF32 || cmp->op == O::VCmpLtF32) &&
            !pred.masks[pred.physical(i.source1)].bit.empty() &&
            std::ranges::none_of(program.instructions, [&](const auto& op) {
                return op.branchTarget == i.programCounter;
            });
        // WQM protects the saved pair. An exact EXEC install releases it,
        // so prove the first result survived through straight-line vector
        // arithmetic up to the new comparison.
        const bool repeat = empty && !wqm;
        if (empty && (restored || second_quad_filter || pred.guarded() ||
                      dst != pair || i.source1.kind != K::VccLo)) return false;
        if (repeat) {
            if (!exact_start || !fresh || cmp->programCounter < exact_start ||
                !pred.pair(i.source0) || pred.physical(i.source0) != pair ||
                pair == pred.physical(i.source1) || pred.saved != pred.none) return false;
            for (unsigned pc = exact_start; pc < cmp->programCounter;) {
                const auto* op = at(pc);
                if (!op || !op->wordCount || op->destination.kind != K::VectorRegister ||
                    (op->op != O::VMadF32 && op->op != O::VFmaF32 && op->op != O::VMacF32 &&
                     op->op != O::VMovB32)) return false;
                pc += 4*op->wordCount;
            }
        } else if (!saved && !(i.source0.kind == K::ExecLo && !wqm && pred.saved == pred.none))
            return false;
        const auto* branch = at(i.programCounter+4);
        const bool bypass = pred.guarded() && pred.regions.back().restore == pred.none;
        const bool guarded_vcc = pred.guarded() && !bypass && fresh;
        bool immediate = false;
        if (guarded_vcc) {
            // EXECZ jumps directly to the inner restore. On that edge no
            // lane is removed. On fallthrough only active VCC bits count,
            // so the existing guarded keep expression handles mixed waves.
            const auto& arm = pred.regions.back();
            const auto* join = at(arm.target);
            const auto* save = at(arm.start);
            const auto* skip = at(arm.start+4);
            if (!saved || pred.regions.size() != 1 || arm.alternate || arm.restore_pc ||
                !save || save->op != O::SAndSaveexecB64 || arm.start+8 > cmp->programCounter ||
                !skip || skip->op != O::SCbranchExecz || skip->branchTarget != arm.target ||
                arm.target != i.programCounter+8 || !join ||
                join->rawWords[0] != (0xbefe0400u | arm.restore)) return false;
        } else if (bypass) {
            const auto& arm = pred.regions.back();
            const auto* vote = at(arm.start);
            const auto* join = at(arm.target);
            if (wqm || !saved || i.source1.kind != K::VccLo || pred.regions.size() != 1 ||
                arm.alternate || !vote || vote->op != O::SCbranchVccz ||
                arm.target != i.programCounter+8 || !join ||
                join->rawWords[0] != (0xbefe0400u | dst)) return false;
        } else if (pred.guarded()) {
            // Both paths must reach the checked local restore. A deferred
            // restore is only allowed outside whole-quad mode.
            const auto& arm = pred.regions.back();
            const auto* join = at(arm.restore_pc ? arm.restore_pc : arm.target);
            if (!saved || i.source1.kind != K::ExecLo || pred.regions.size() != 1 ||
                arm.restore == pred.none || !join || arm.target < i.programCounter+8 ||
                join->rawWords[0] != (0xbefe0400u | arm.restore)) return false;
            if (wqm && (exact_writes || !branch || branch->branchTarget != i.programCounter+36 ||
                        !packed_arm(program,arm,dst,i.programCounter))) return false;
        } else {
            const auto* set = at(i.programCounter+8);
            if (!pred.pair(i.source1) || !set || !set->unsupportedReason.empty()) return false;
            immediate = wqm && !empty && fresh && set->rawWords[0] == (0xbefe0400u | dst);
            if (!immediate && set->rawWords[0] != ((wqm ? 0xbefe0a00u : 0xbefe0400u) | dst))
                return false;
        }
        if (!branch || branch->op != O::SCbranchScc0 || branch->wordCount != 1 ||
            !branch->unsupportedReason.empty()) return false;
        const auto target = branch->branchTarget;
        if (empty && target != empty) return false;
        if (target <= i.programCounter+12 || !disabled_exit(program,target)) return false;
        const auto* exp = at(target+4);
        // A matching null export on both exits still needs the ordinary
        // live export validation. Never infer a color target from it.
        const auto* live = at(i.programCounter+12);
        const bool null_exit = bypass && live && live->op == O::Exp && live->wordCount == 2 &&
            live->rawWords[0] == 0xf8001890u && !live->rawWords[1] && target == i.programCounter+24 &&
            exp && exp->rawWords[0] == live->rawWords[0];
        // Distinguish the exact depth-only tail from leading depth plus
        // color. Neither form grants permission to bind a depth attachment.
        depth_only = !empty && !wqm && !pred.guarded() && fresh && target == i.programCounter+24 &&
            exp->rawWords[0] == 0xf8001880u && live && terminal_depth(program,i,*live);
        const auto* depth = target >= 20 ? at(target-20) : nullptr;
        const bool depth_exit = exp && exp->rawWords[0] == 0xf8001880u && depth &&
            depth->op == O::Exp && depth->rawWords[0] == 0xf8001081u &&
            depth->programCounter > i.programCounter+8 && fresh && (wqm || guarded_vcc) &&
            std::ranges::none_of(program.instructions, [&](const auto& op) {
                return op.branchTarget > depth->programCounter && op.branchTarget < target;
            });
        if (!null_exit && !depth_exit && !depth_only &&
            ((exp->rawWords[0] & ~0x470u) != 0xf8001800u || exp->exportTarget >= 8))
            return false;
        immediate_restore = immediate ? i.programCounter+8 : 0;
        exact_start = !empty && !wqm && !pred.guarded() ? i.programCounter+12 : 0;
        guarded_compare = guarded_vcc;
        scalar_filter = bypass || guarded_vcc;
        arm_filter = pred.guarded() && !scalar_filter;
        packed_filter = wqm && arm_filter;
        // Reuse the conjunction of lane bits for both forms. Exact EXEC
        // has no further helper work and confers no wave activity proof.
        second_quad_filter = empty != 0;
        restored = repeat;
        empty = target;
        pair = dst;
        return true;
    }

    void check_live(const ShaderRecompiler::RdnaInstruction& i, const PixelPredicates& pred,
                    bool wqm, bool verified_draw, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using F = RdnaInstructionFamily;
        if (!empty) return check_coordinates(i,wqm && !pred.guarded(),require);
        // The pack instructions alone are not destination evidence. On a
        // verified draw PixelExports still checks the format and routing.
        if (packed_filter && i.op == O::Exp && !verified_draw)
            throw std::runtime_error("missing pixel render state for packed export at byte " +
                                     std::to_string(i.programCounter));
        if (immediate_restore && !restored) require(i.programCounter == immediate_restore);
        // A discarded wave might have skipped every resource access.
        const bool table = i.programCounter < bound_sample_pc && wave == Activity::active &&
            (i.op == O::SLoadDwordx8 || i.op == O::SLoadDwordx4);
        const bool scalar = second_quad_filter && i.op == O::SBufferLoadDword &&
            (wave == Activity::active || (verified_draw && wave == Activity::unresolved));
        if (i.family == F::SMEM && (restored || !wqm || pred.saved != pair || pred.guarded() ||
                                    !(table || scalar)))
            throw std::runtime_error("unproven pixel scalar read path at byte " +
                                     std::to_string(i.programCounter));
        if (restored) {
            // A plain lane-local move may prepare an export. The normal
            // operand checks still validate both source and destination.
            const auto src = i.rawWords[0] & 511u;
            const bool move = i.op == O::VMovB32 && i.family == F::VOP1 && (src < 249 || src >= 255);
            require(move || i.op == O::Exp || i.op == O::SEndpgm);
        }
        // Only a proven nonempty wave can require a new binding. The
        // checked WQM restore retains all helpers when no lanes were
        // removed. PixelInputs still checks descriptors, sources and VM waits.
        const bool sample = wave == Activity::active && wqm && pred.saved == pair &&
            !pred.guarded() && !restored && i.op == O::ImageSample &&
            i.imageDimension == RdnaImageDimension::Dim2D;
        require(i.programCounter < empty && (i.family != F::MIMG || sample) && i.family != F::MUBUF &&
                i.family != F::MTBUF &&
                i.op != O::SWqmB64 && i.op != O::VWritelaneB32 && i.op != O::VReadlaneB32 &&
                i.op != O::VReadfirstlaneB32 && !i.source0.dpp && !i.source0.dpp8);
        // Leave EXEC unchanged until the ordinary arm join, then require
        // the filtered outer restore. Keep the intervening work lane-local.
        if ((arm_filter || guarded_compare) && !restored) {
            const bool vector = i.family == F::VOP1 || i.family == F::VOP2 || i.family == F::VOP3;
            const bool restore = i.op == O::SMovB64 && (!pred.guarded() ||
                                 i.programCounter == pred.regions.back().target);
            require(restore || (vector && i.destination.kind == RdnaOperandKind::VectorRegister));
        }
        if (i.op == O::SMovB64 && !pred.guarded()) {
            require((wqm || arm_filter || scalar_filter) && i.rawWords[0] == (0xbefe0400u | pair));
            restored = true;
        }
        check_coordinates(i,wqm && !pred.guarded(),require);
    }

    // WQM adds lanes. A value computed under exact EXEC (even P1 of
    // a later P2) need not exist on those helpers. With such a prefix,
    // accept only coordinates rebuilt by full-quad interpolation. The
    // ordinary input checks still validate matching channels and waits.
    bool exact_writes{};
    std::bitset<256> quad_p1, quad_uv;

    void check_coordinates(const ShaderRecompiler::RdnaInstruction& i,
                           bool whole_quad, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        if (empty && exact_writes && i.op == O::ImageSample &&
            i.imageSampleFlags != RdnaImageSampleFlagLod) {
            const unsigned first = i.imageSampleFlags == RdnaImageSampleFlagBias;
            for (unsigned n = first; n < first+2; ++n) {
                const auto r = VectorMemory::address(i,n,first+2,require);
                require(r < quad_uv.size() && quad_uv[r]);
            }
        }
        if (i.op == O::SWqmB64) {
            quad_p1.reset();
            quad_uv.reset();
        }
        if (i.destination.kind != RdnaOperandKind::VectorRegister) return;
        if (!whole_quad) exact_writes = true;
        // Track both phases from the first expansion. A later narrowed
        // write can require this proof without touching either coordinate.
        const unsigned dst = i.destination.reg;
        if (dst >= quad_uv.size()) return; // ordinary operand validation rejects this
        // Check addresses above before an overlapping sample replaces them.
        const bool complete = whole_quad && i.op == O::VInterpP2F32 && quad_p1[dst];
        const unsigned count = std::max(1u,unsigned(i.dataDwordCount));
        for (unsigned n = dst; n < dst+count && n < quad_uv.size(); ++n) {
            quad_p1.reset(n);
            quad_uv.reset(n);
        }
        if (whole_quad && i.op == O::VInterpP1F32) quad_p1.set(dst);
        if (complete) quad_uv.set(dst);
    }
};
}
