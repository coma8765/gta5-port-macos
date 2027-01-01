#pragma once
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
    std::string keep;
    bool restored{}, arm_filter{}, scalar_filter{}, second_quad_filter{};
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
        if (wave != Activity::inactive || empty - start < 16) return start;
        const auto* restore = FindInstructionAtProgramCounter(program,empty-16);
        const auto* exp = FindInstructionAtProgramCounter(program,empty-12);
        if (restore && restore->rawWords[0] == (0xbefe0400u | pair) &&
            exp && exp->op == RdnaOpcode::Exp && exp->wordCount == 2)
            return restore->programCounter;
        return start;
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
        // Whole-quad expansion of a subset cannot add a new quad. Every
        // surviving quad still executes with all its helpers, but only
        // surviving original lanes may contribute to the final export.
        if (empty && (!wqm || restored || second_quad_filter || pred.guarded() ||
                      !saved || dst != pair || i.source1.kind != K::VccLo)) return false;
        if (!saved && !(i.source0.kind == K::ExecLo && !wqm && pred.saved == pred.none)) return false;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto* branch = at(i.programCounter+4);
        const bool bypass = pred.guarded() && pred.regions.back().restore == pred.none;
        if (bypass) {
            const auto& arm = pred.regions.back();
            const auto* vote = at(arm.start);
            const auto* join = at(arm.target);
            if (wqm || !saved || i.source1.kind != K::VccLo || pred.regions.size() != 1 ||
                arm.alternate || !vote || vote->op != O::SCbranchVccz ||
                arm.target != i.programCounter+8 || !join ||
                join->rawWords[0] != (0xbefe0400u | dst)) return false;
        } else if (pred.guarded()) {
            // One ordinary EXEC arm, with no added helpers. EXECZ can
            // bypass this write only when every bit it removes is zero.
            // Both paths must reach the checked restore. A deferred
            // restore still subjects every intervening read to check_live.
            const auto& arm = pred.regions.back();
            const auto* join = at(arm.restore_pc ? arm.restore_pc : arm.target);
            if (wqm || !saved || i.source1.kind != K::ExecLo || pred.regions.size() != 1 ||
                arm.restore == pred.none || !join || arm.target < i.programCounter+8 ||
                join->rawWords[0] != (0xbefe0400u | arm.restore)) return false;
        } else {
            const auto* set = at(i.programCounter+8);
            if (!pred.pair(i.source1) || !set || !set->unsupportedReason.empty() ||
                set->rawWords[0] != ((wqm ? 0xbefe0a00u : 0xbefe0400u) | dst)) return false;
        }
        if (!branch || branch->op != O::SCbranchScc0 || branch->wordCount != 1 ||
            !branch->unsupportedReason.empty()) return false;
        const auto target = branch->branchTarget;
        if (empty && target != empty) return false;
        if (target <= i.programCounter+12 || program.instructions.back().programCounter != target+12)
            return false;
        const auto* done = at(target-4);
        const auto* clear = at(target);
        const auto* exp = at(target+4);
        const auto* end = at(target+12);
        // A matching null export on both exits still needs the ordinary
        // live export validation. Never infer a color target from it.
        const auto* live = at(i.programCounter+12);
        const bool null_exit = bypass && live && live->op == O::Exp && live->wordCount == 2 &&
            live->rawWords[0] == 0xf8001890u && !live->rawWords[1] && target == i.programCounter+24 &&
            exp && exp->rawWords[0] == live->rawWords[0];
        if (!done || done->op != O::SEndpgm || !clear || clear->rawWords[0] != 0xbefe0480u ||
            !exp || exp->op != O::Exp || exp->wordCount != 2 || !exp->unsupportedReason.empty() ||
            (!null_exit && ((exp->rawWords[0] & ~0x470u) != 0xf8001800u || exp->exportTarget >= 8)) ||
            exp->exportEnableMask || !exp->exportValidMask ||
            !exp->exportIsLast || exp->rawWords[1] || !end || end->rawWords[0] != 0xbf810000u)
            return false;
        scalar_filter = bypass;
        arm_filter = pred.guarded() && !bypass;
        second_quad_filter = empty != 0;
        empty = target;
        pair = dst;
        return true;
    }

    void check_live(const ShaderRecompiler::RdnaInstruction& i, const PixelPredicates& pred,
                    bool wqm, bool verified_draw, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using F = RdnaInstructionFamily;
        if (!empty) return;
        if (restored) {
            // A plain lane-local move may prepare an export. The normal
            // operand checks still validate both source and destination.
            const auto src = i.rawWords[0] & 511u;
            const bool move = i.op == O::VMovB32 && i.family == F::VOP1 && (src < 249 || src >= 255);
            require(move || i.op == O::Exp || i.op == O::SEndpgm);
        }
        // A discarded wave might have skipped every resource access.
        if (i.family == F::SMEM && !(second_quad_filter &&
            (wave == Activity::active || (verified_draw && wave == Activity::unresolved)) &&
            wqm && pred.saved == pair && !pred.guarded() && i.op == O::SBufferLoadDword))
            throw std::runtime_error("unproven pixel scalar read path at byte " +
                                     std::to_string(i.programCounter));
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
        if (arm_filter && !restored) {
            const bool vector = i.family == F::VOP1 || i.family == F::VOP2 || i.family == F::VOP3;
            const bool restore = i.op == O::SMovB64 && (!pred.guarded() ||
                                 i.programCounter == pred.regions.back().target);
            require(restore || (vector && i.destination.kind == RdnaOperandKind::VectorRegister));
        }
        if (i.op == O::SMovB64 && !pred.guarded()) {
            require((wqm || arm_filter || scalar_filter) && i.rawWords[0] == (0xbefe0400u | pair));
            restored = true;
        }
    }
};
}
