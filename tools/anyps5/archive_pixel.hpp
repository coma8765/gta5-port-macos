#pragma once

#include "archive_pixel_guarded_read.hpp"
#include "archive_pixel_exec_sampler_396.hpp"
#include "archive_pixel_vcc_descriptor_72.hpp"
#include "archive_pixel_vcc_parent_212.hpp"
#include "archive_pixel_exec_descriptor_84.hpp"
#include "archive_pixel_exec_late_descriptor.hpp"
#include "archive_pixel_exec_buffer_eight.hpp"
#include "archive_pixel_direct_exec_word.hpp"
#include "archive_pixel_exec_quad_632.hpp"
#include "archive_pixel_nested_compare_764.hpp"
#include "archive_pixel_direct_exec_112.hpp"
#include "archive_pixel_dual_scc_pair.hpp"
#include "archive_pixel_pair_compare.hpp"
#include "archive_pixel_pair_multiply.hpp"
#include "archive_pixel_pair_word.hpp"
#include "archive_pixel_second_multiply.hpp"
#include "archive_pixel_nested_exec_pair.hpp"
#include "archive_pixel_single_exec_pair.hpp"
#include "archive_pixel_guarded_move.hpp"
#include "archive_pixel_sibling_save.hpp"
#include "archive_pixel_sibling_word.hpp"
#include "archive_pixel_outer_vm_wait.hpp"
#include "archive_pixel_post_sibling_word.hpp"
#include "archive_pixel_cmpx_lt_restore.hpp"
#include "archive_pixel_scc.hpp"
#include "archive_pixel_quad_taken_scc.hpp"
#include "archive_pixel_saved_vote.hpp"
#include "archive_pixel_saved_vcc_word.hpp"
#include "archive_pixel_multi_vote_word.hpp"
#include "archive_pixel_math.hpp"
#include "archive_pixel_writeback.hpp"
#include "archive_pixel_mask_loop.hpp"
#include "archive_pixel_abs_exec.hpp"
#include "archive_pixel_packed_abs.hpp"
#include "archive_sdwa.hpp"
#include "archive_exec_compare.hpp"
#include "archive_exec_suffix.hpp"
#include "archive_alu.hpp"
#include "archive_relative.hpp"
#include "archive_program.hpp"
#include "archive_pixel_exec_spill.hpp"
#include "archive_pixel_wqm_spill.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <array>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#include <unordered_set>

namespace archive_graphics {
// Operate on bits until the MRT conversion. In particular a packed half
// pair is not a float, and must survive moves through both register files.
inline PixelStage pixel_msl(const ShaderRecompiler::RdnaProgram& program, const PixelRequest& request = {},
                            const PixelWriteback* output = nullptr) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    using O = RdnaOpcode;
    using F = RdnaInstructionFamily;
    PixelStageBuilder result;
    std::vector<PixelScc> controls;
    PixelSignedQuad112 signed_quad;
    unsigned bit_branch = 0;
    uint32_t bit_mask = 0;
    ScalarOffset bit_source;
    PixelVccDescriptor72 vcc_descriptor;
    PixelVccParent212 vcc_parent;
    PixelQuadTakenScc taken_quad;
    std::string unsigned_bit;
    ScalarOffset unsigned_source;
    std::optional<unsigned> write_pc;
    if (output) {
        if (!request.linked) throw std::runtime_error("output requires a linked draw");
        write_pc = output->validate(program,request.users,request.memory);
    }
    PixelExports exports;
    PixelCoverage coverage;
    PixelDirectExec112 direct112;
    PixelDualSccPair dual_pair;
    PixelPairCompare pair_compare;
    PixelPairWord pair_word;
    PixelAbsExec abs_exec;
    PixelInputs inputs(request);
    ScalarMemory sm(0);
    ProgramAdd relocation;
    PixelPredicates pred;
    PixelReadChoice choices;
    PixelExecBufferEight eight;
    PixelDirectExecWord direct_word;
    PixelExecQuad632 exec_quad;
    PixelNestedExecPair nested;
    PixelExecDescriptor84 shared_sampler;
    PixelExecLateDescriptor late_descriptor;
    PixelSingleExecPair single_pair;
    PixelMultiVoteWord multi_vote;
    PixelSiblingWord sibling_word;
    PixelPostSiblingWord post_word;
    PixelCmpxLtRestore cmpx_lt;
    // Defer binding until VCCZ actually consumes this definition. SGPRs
    // can be recycled in between, so retain their compare-time provenance.
    struct UniformCompare {
        std::string bit;
        ScalarCompare op;
        unsigned reg;
        ScalarMemory source;
    };
    std::optional<UniformCompare> comparison;
    std::optional<PixelSavedVote> saved_vote;
    std::optional<PixelSavedVccWord> saved_word;
    const auto lane_width = pixel_lane_width(request,program);
    PixelExecSpill exec_spill;
    // Direct EXEC operands are opaque. They can only be reassembled as
    // the original mask on an unmodified, known-width entry path.
    PixelExecSpill entry_spill;
    PixelWqmSpill wqm_spill;
    auto& saved = pred.saved;
    auto& literals = pred.literals;
    auto& masks = pred.masks;
    std::map<unsigned,std::string> spills;
    std::array<bool,256> position_spilled{};
    // Track the emitted definition, never the register number. A new
    // writer or an uncertain join must prove uniformity again.
    std::unordered_set<std::string> uniform_values;
    auto uniform_source = [&](const RdnaOperand& op, const std::string& value) {
        return op.kind != K::VectorRegister || uniform_values.contains(value);
    };
    bool uniform_prefix = true;
    bool floor_convert = false, scale_abs = false;
    bool cube = false, unpack = false, classify = false, turns = false;
    bool clean_quad_entry = false;
    bool wqm = false, quad = false, median = false;
    std::string args, body;
    bool pending = false, norm = false, ended = false, pack = false;
    unsigned pc = 0, skip_until = 0;
    unsigned opcode = 0;
    unsigned joined_restore = 0, image_restore = 0;
    auto physical = PixelPredicates::physical;
    auto require = [&](bool ok, std::source_location at = std::source_location::current()) {
        if (!ok) throw LoweringError("unsupported pixel operation at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")", at);
    };
    auto read = [&](const RdnaOperand& operand) -> std::string {
        switch (operand.kind) {
        case K::VectorRegister:
            require(operand.reg < inputs.regs.size());
            if (inputs.regs[operand.reg].empty()) {
                require(!inputs.pending[operand.reg] && !inputs.partial[operand.reg] &&
                        !pred.conditional[operand.reg] && !position_spilled[operand.reg]);
                const auto component = inputs.position[operand.reg];
                if (!component) {
                    const auto reason = request.linked ? "undefined v" : "pixel input layout unavailable for undefined v";
                    throw std::runtime_error(reason + std::to_string(operand.reg) + " at byte " + std::to_string(pc));
                }
                result.position = true;
                return std::string("as_type<uint>(position.") + component + ")";
            }
            return inputs.get(operand.reg,require);
        case K::VccLo: case K::VccHi: case K::ScalarRegister:
            if (!literals.at(physical(operand)).empty()) return literals[physical(operand)];
            if (sm.direct(physical(operand),1)) {
                const auto reg = physical(operand);
                result.user_words = std::max(result.user_words, reg+1);
                return "user_data[" + std::to_string(reg) + "]";
            }
            return sm.read(physical(operand));
        case K::LiteralConstant: case K::IntegerInlineConstant: case K::FloatInlineConstant:
            return std::to_string(operand.value) + "u";
        default: throw std::runtime_error("unsupported pixel operand at byte " + std::to_string(pc) +
                                    " (RDNA op " + std::to_string(opcode) + ")");
        }
    };
    auto plain = [](const RdnaOperand& op, bool fp_source=false, bool fp_dest=false,
                    bool subword=false, bool scale=false) {
        return (fp_dest || !op.explicitSdwaDst) && (subword || (!op.sdwaSext && op.sdwaSel == 6)) &&
               !op.dpp && !op.dpp8 && (fp_source || (!op.negate && !op.absolute)) &&
               (fp_dest || !op.clamp) &&
               !op.opSel && !op.opSelHi && !op.negateHi &&
               (!op.omod || (fp_dest && (op.explicitSdwaDst || scale) && op.omod <= 3));
    };
    RelativeSource relative;
    const auto back_edges = PixelLoop::edges(program);
    std::optional<PixelLoop> loop, outer, row;
    std::optional<PixelMaskLoop> mask_loop;
    std::vector<PixelLoop> retained_loops;
    std::bitset<256> retained_writes;
    std::string retained_vcc;
    unsigned retained_compare = 0, retained_reg = 0, retained_end = 0, retained_pair = pred.none;
    unsigned complement_pc = 0;
    const RdnaInstruction* retained_read = nullptr;
    std::string arm_vote;
    unsigned vote_join = 0;
    for (const auto& i : program.instructions) try {
        opcode = static_cast<unsigned>(i.op);
        if (i.family == F::MIMG) require(shared_sampler.permits_sample(pc));
        uniform_prefix = uniform_prefix && pred.preserves_uniformity(i);
        exec_spill.check(i,require);
        if (wqm_spill.live()) {
            require(wqm && pc >= skip_until);
            wqm_spill.check(i,pred,inputs,sm,pending,require);
        }
        if (entry_spill.high != entry_spill.none && entry_spill.low == entry_spill.none)
            require(!wqm && !pred.guarded() && i.op != O::SWqmB64 && i.op != O::SAndSaveexecB64 &&
                    i.op != O::SAndn1SaveexecB64 &&
                    i.op != O::SMovB64 && (i.family != F::SOPP || i.op == O::SWaitcnt || i.op == O::SNop));
        if (entry_spill.restoring != entry_spill.none) require(i.op == O::VReadlaneB32);
        if (ended && coverage.empty && pc >= coverage.empty) {
            // The exact terminal empty export was checked at the filter.
            require(i.programCounter == pc && pc <= coverage.empty+12);
            pc += 4*i.wordCount;
            continue;
        }
        require(i.programCounter == pc && !ended && (!exports.done || i.op == O::SEndpgm));
        if (pc < skip_until) {
            pc += 4*i.wordCount;
            continue;
        }
        // Only straight-line vector moves may separate the local comparison
        // from its consumer. Never promote this proof to PixelMask::uniform.
        if (i.op != O::VMovB32 && i.op != O::SCbranchVccz) arm_vote.clear();
        // A nested load owns its entire queue. Its drain must precede
        // the bypass target, even if the target itself is a wait.
        if (vote_join && pc == vote_join) require(choices.waiting.empty());
        const bool delayed = pc < vote_join && !choices.waiting.empty();
        if (delayed) {
            // Only lane-local arithmetic can overlap the load. The normal
            // operand checks reject reads of the four invalidated words.
            require(PixelReadChoice::before_drain(i));
        } else if (pc < vote_join) {
            // Literal scratch writes invalidate their pair and are forgotten
            // at the join. SMEM must still pass the scalar issue check.
            require(i.family == F::SMEM ||
                    ((i.family == F::VOP1 || i.family == F::VOP2 || i.family == F::VOP3) &&
                     i.destination.kind == K::VectorRegister) ||
                    (i.op == O::SMovB32 && i.source0.kind == K::LiteralConstant &&
                     i.destination.kind == K::VccLo));
        }
        // A filtered load can overlap lane-local MADs. Its destination is
        // invalid in ScalarMemory until the drain, so read() rejects a RAW.
        // Ordinary read choices still allow only mask writes or another choice.
        const bool filtered_mad = coverage.second_quad_filter && i.op == O::VMadF32 &&
                                  i.family == F::VOP3 && i.destination.kind == K::VectorRegister;
        const bool pair_arm = pair_compare.contains(pc);
        // The four conditional words remain unreadable until their common drain.
        if (pair_arm && !choices.waiting.empty())
            require(choices.waiting.size() == (pc == pair_compare.compare+136 ? 8 : 4));
        else if (!choices.waiting.empty() && !delayed && !filtered_mad &&
                 pc >= eight.drain && pc >= direct_word.drain && pc >= exec_quad.drain &&
                 pc >= single_pair.drain && pc >= cmpx_lt.drain &&
                 pc >= sibling_word.drain && pc >= post_word.drain &&
                 i.op != O::SWaitcnt && i.op != O::SCbranchVccz) {
            require((i.op == O::SAndB64 || i.op == O::VCmpLtF32) && pred.pair(i.destination));
            for (const auto& word : choices.waiting) require((word.dst & ~1u) != physical(i.destination));
        }
        if (joined_restore && pc == joined_restore) {
            joined_restore = 0; // Already selected the live VGPRs at the common suffix.
            pc += 4;
            continue;
        }
        if (pc < retained_end) {
            if (retained_loops.empty() && back_edges.contains(pc)) {
                const auto last = back_edges.at(pc);
                require(last > pc && last < retained_end && !pending && inputs.issued == inputs.retired &&
                        pred.regions.size() == 2 && pred.regions.back().target == retained_end &&
                        PixelMaskLoop::retained_pair(retained_loops,program,pc,last));
            }
            if (PixelMaskLoop::lower_counted(retained_loops,pc,pred,inputs,sm,body,require)) {
                if (pc == retained_loops.back().latch) {
                    PixelMaskLoop::retained_literals(program,retained_loops.back(),pred);
                    retained_loops.clear();
                    retained_writes.reset();
                    retained_vcc.clear();
                }
                pc += 4;
                continue;
            }
            // A pre-WQM or loop-carried value need not cover helpers.
            // Require an in-place read of a fresh straight-line definition.
            // Keep both loop matchers on their original arithmetic subset.
            if (i.op == O::VRsqF32) {
                const auto r = i.source0.reg;
                require(retained_loops.empty() && PixelMaskLoop::retained_rsq(i) &&
                        retained_writes[r] && !inputs.regs[r].empty());
            } else if (i.op == O::VCmpLtF32) {
                // 0 < VGPR uses the latest full write under this exact EXEC.
                // write_pair protects saved masks and records both VCC words
                // for invalidation at the join, even if EXECZ skips the arm.
                const auto r = i.source1.reg;
                require(retained_loops.empty() && PixelMaskLoop::retained_lt(i) &&
                        retained_writes[r] && !inputs.regs[r].empty() &&
                        !pending && inputs.issued == inputs.retired);
            } else if (i.op == O::VCndmaskB32) {
                // A scalar write to either half invalidates the comparison.
                // Read the latest full VGPR before emit_bits replaces any alias.
                const auto r = i.source1.reg;
                require(retained_loops.empty() && PixelMaskLoop::retained_select(i) &&
                        !retained_vcc.empty() && masks[106].bit == retained_vcc &&
                        retained_writes[r] && !inputs.regs[r].empty() &&
                        !pending && inputs.issued == inputs.retired);
            } else require(PixelMaskLoop::retained_effect(i));
        }
        vcc_descriptor.check(program,i,pred,inputs,sm,require);
        if (pred.guarded()) pred.filter_join(pc,inputs,body,require);
        if (pred.guarded() && pred.regions.back().target == pc && pred.regions.back().restore_pc) {
            joined_restore = pred.regions.back().restore_pc;
            pred.join(pc,inputs,body,require);
        }
        while (pred.guarded() && pc == pred.regions.back().target &&
               (pred.regions.back().restore == pred.none || pred.regions.back().outer_restore))
            pred.join(pc,inputs,body,require);
        multi_vote.check(i,pred,require);
        // Inspect the successor before contains() retires the pair and clears VCC.
        const bool pair_mul = pixel_pair_multiply(dual_pair,i,pred,sm,result.reads);
        if (pair_mul) pair_word.match(program,pc,dual_pair.start,sm,result.reads);
        if (dual_pair.start && pc == dual_pair.start+28 && !pending && !wqm &&
            !pred.guarded() && choices.waiting.empty() && inputs.issued == inputs.retired)
            pair_compare.match(program,pc,coverage,pred,sm,result.reads);
        const bool dual = dual_pair.contains(pc,pred) || pair_arm;
        const bool second_mul = pixel_second_multiply(program,pair_word,i);
        const bool covered_word = pair_word.contains(pc,pred);
        if (dual || pair_mul || covered_word || second_mul) coverage.check_coordinates(i,false,require);
        else coverage.check_live(i,pred,wqm,request.linked && request.verified_draw,require);
        if (write_pc == pc) {
            output->emit(i,inputs,body,require);
            pc += 8;
            continue;
        }
        // A straight-line saved EXEC differs from activity(), which
        // tracks scalar branch bypasses. Keep queue and restore checks.
        const bool empty_exec = !wqm && !loop && !outer && !pred.expanding &&
            pred.regions.size() == 1 && pred.regions.front().restore != pred.none &&
            !pred.regions.front().target && pred.regions.front().condition == "false" &&
            inputs.issued == inputs.retired;
        const bool masked_write = inputs.masked_write(i,empty_exec);
        // On an unconditional edge directly to a full VM wait, no
        // instruction can consume a local result before that drain. Apply
        // it to this arm only, before guard() restores the incoming queue.
        // The other arm still starts with its own original pending set.
        if (!loop && i.op == O::SBranch && i.family == F::SOPP && i.wordCount == 1 &&
            pred.guarded() && pred.regions.back().restore == pred.none &&
            pred.regions.back().target == pc+4 && i.branchTarget > pc+4) {
            const auto* next = FindInstructionAtProgramCounter(program,i.branchTarget);
            if (next && next->op == O::SWaitcnt && next->wordCount == 1 &&
                next->rawWords[0] == 0xbf8c3f70u && next->unsupportedReason.empty())
                inputs.wait(0);
        }
        inputs.guard(pred.regions.size(),require);
        if (pred.guarded()) {
            for (const auto& r : pred.regions) {
                if (!r.target) continue;
                require(pc < r.target || (&r == &pred.regions.back() && pc == r.target &&
                        (i.op == O::SMovB64 || i.op == O::SAndn2B64)));
            }
            require((masked_write || i.family != F::MUBUF || pc == late_descriptor.consumer ||
                     vcc_descriptor.formatted.load(pc)) &&
                    i.family != F::EXP &&
                    (i.op != O::VWritelaneB32 || wqm_spill.counter_store(pc)) &&
                    (i.op != O::VReadlaneB32 || wqm_spill.filtered || wqm_spill.retained_arm(pc)));
            // No other control edge or scalar effect may change this mask.
            // SMEM still goes through the wave-activity check below.
            const auto end = pred.regions.back().filter_restore;
            if (end && pc != end)
                require((i.family == F::VOP1 && i.destination.kind == K::VectorRegister) ||
                        i.family == F::SMEM);
            if (pred.expanding)
                require(i.op == O::VRcpF32 || i.op == O::VMulF32 ||
                        i.op == O::VInterpP1F32 || i.op == O::VInterpP2F32 ||
                        (i.op == O::SMovB64 && i.destination.kind == K::ExecLo &&
                         pc < pred.regions.back().target));
        }
        if (masked_write) {
            pc += 4*i.wordCount;
            continue;
        }
        if (row && pc == row->entry) {
            require(outer && !loop && inputs.issued == inputs.retired);
            loop = std::move(*row);
            row.reset();
            loop->begin(pred,inputs,sm,body,require);
        }
        if (!mask_loop && !loop && (!pred.guarded() || outer) && !joined_restore && inputs.issued == inputs.retired &&
            entry_spill.high == entry_spill.none && exec_spill.high == exec_spill.none) {
            const auto it = back_edges.find(pc);
            if (it != back_edges.end() && it->second) {
                PixelLoop candidate;
                PixelMaskLoop masked;
                if (!outer && !pred.guarded() && wqm && saved != pred.none && !coverage.empty &&
                    !image_restore && choices.waiting.empty() && i.op == O::SCbranchExecz &&
                    masked.match(program,pc,it->second,pred)) {
                    mask_loop = std::move(masked);
                    mask_loop->begin(pred,inputs,sm,body,require);
                } else if (candidate.match(program,pc,it->second,pred)) {
                    loop = std::move(candidate);
                    loop->begin(pred,inputs,sm,body,require);
                } else if (!outer) {
                    PixelLoop grid, inner, arms;
                    if (grid.match_grid(program,pc,it->second,pred,inner)) {
                        outer = std::move(grid);
                        row = std::move(inner);
                        outer->begin(pred,inputs,sm,body,require);
                    } else if (arms.match_arms(program,pc,it->second,pred)) {
                        outer = std::move(arms);
                        outer->begin(pred,inputs,sm,body,require);
                    }
                }
            }
        }
        if (outer && (pc == outer->latch || (outer->exit_test && pc == outer->exit_test))) {
            require(!loop && !pred.guarded());
            outer->branch(pc,pred,inputs,sm,body,require);
            if (pc == outer->latch) outer.reset();
            pc += 4;
            continue;
        }
        if (loop && (pc == loop->latch || (loop->exit_test && pc == loop->exit_test))) {
            loop->branch(pc,pred,inputs,sm,body,require);
            if (pc == loop->latch) loop.reset();
            pc += 4;
            continue;
        }
        const bool mad = i.op == O::VMadF32 || i.op == O::VFmaF32;
        // OMOD follows the separate multiply and add. Accept plain half
        // or double with NEG on SRC0 and SRC2 and three VGPR operands.
        const bool scaled_mad = i.op == O::VMadF32 && i.family == F::VOP3 &&
            !(i.rawWords[0] & 0xff00u) &&
            ((i.destination.omod == 3 && (i.rawWords[1] >> 27) == 3) ||
             (i.wordCount == 2 && i.destination.omod == 1 && (i.rawWords[1] >> 27) == (1u | (5u << 2)) &&
              i.source0.kind == K::VectorRegister && i.source1.kind == K::VectorRegister &&
              i.source2.kind == K::VectorRegister));
        const bool med3 = i.op == O::VMed3F32 && i.family == F::VOP3;
        const bool med_inline = med3 && i.wordCount == 2 && i.source0.kind == K::FloatInlineConstant &&
                                i.source1.kind == K::VectorRegister && i.source2.kind == K::IntegerInlineConstant;
        const bool med_abs = med_inline && (i.rawWords[0] & 0xff00u) == 0x0200u &&
                             i.source1.absolute && !i.source1.negate;
        const bool med_neg = med_inline && !(i.rawWords[0] & 0xff00u) &&
                             !i.source1.absolute && i.source1.negate;
        const bool mac64 = i.op == O::VMacF32 && i.family == F::VOP3;
        const bool sdwa = i.destination.explicitSdwaDst;
        const bool move_sdwa = sdwa && i.op == O::VMovB32;
        // VOPC encodes an optional scalar pair instead of an SDWA VGPR destination.
        const bool compare_mods = i.family == F::VOPC && i.opcodeId < 16 && i.wordCount == 2 &&
                                  (i.rawWords[0] & 511u) == 249;
        const bool cube_op = i.op == O::VCubeidF32 || i.op == O::VCubescF32 ||
                             i.op == O::VCubetcF32 || i.op == O::VCubemaF32;
        const bool minmax3 = i.op == O::VMax3F32 || i.op == O::VMin3F32;
        const bool mods = ((mad || minmax3 || cube_op) && i.family == F::VOP3) || mac64 || sdwa;
        if (sdwa) {
            // Only MOV handles subword selection and destination preservation.
            require(i.wordCount == 2 && (move_sdwa || i.destination.sdwaDstUnused == 0) &&
                    (i.rawWords[0] & 511u) == 249 &&
                    !(i.rawWords[1] & (i.family == F::VOP1 ? 0xff400000u : 0x40400000u)));
            switch (i.op) {
            case O::VMovB32:
                require(i.family == F::VOP1);
                break;
            case O::VLshlrevB32: case O::VLshrrevB32: case O::VAshrrevI32: case O::VSubNcU32:
                // DWORD, no integer clamp, scale, sign extension or source modifiers.
                require(i.family == F::VOP2 && (i.rawWords[1] & 0x7f7fff00u) == 0x06060600u);
                break;
            case O::VFloorF32:
                // DWORD VGPR to DWORD VGPR, DIV2 only, with default FP32 denormal handling.
                require(i.family == F::VOP1 && (i.rawWords[0] & 0xfe01ffffu) == 0x7e0048f9u &&
                        (i.rawWords[1] & 0xffffff00u) == 0x0006c600u &&
                        i.source0.kind == K::VectorRegister && i.source0.reg == (i.rawWords[1] & 255u) &&
                        !i.source0.negate && !i.source0.absolute && !i.destination.clamp &&
                        i.destination.omod == 3 && i.destination.reg == ((i.rawWords[0] >> 17) & 255u) &&
                        (!request.float_mode || !(*request.float_mode & 0x30u)));
                break;
            case O::VSqrtF32:
                // Unmodified DWORD VGPR to DWORD VGPR. emit_float clamps the root.
                require(i.family == F::VOP1 && (i.rawWords[1] & 0xffffff00u) == 0x00062600u &&
                        i.source0.kind == K::VectorRegister && i.source0.reg == (i.rawWords[1] & 255u) &&
                        !i.source0.negate && !i.source0.absolute && i.destination.clamp &&
                        !i.destination.omod && i.destination.reg == ((i.rawWords[0] >> 17) & 255u));
                break;
            case O::VCeilF32:
                // Negated DWORD VGPR, full write, no output modifiers.
                require(i.family == F::VOP1 && (i.rawWords[1] & 0xffffff00u) == 0x00160600u &&
                        i.source0.kind == K::VectorRegister && i.source0.negate);
                break;
            case O::VCvtU32F32:
                require(!(i.rawWords[1] & 0xe000u));
                break;
            case O::VFractF32: case O::VRsqF32: case O::VRcpF32:
            case O::VAddF32: case O::VSubF32: case O::VSubrevF32:
            case O::VMulF32: case O::VMinF32: case O::VMaxF32:
            case O::VExpF32: case O::VLogF32: case O::VTruncF32: break;
            case O::VCndmaskB32:
                require((i.rawWords[1] & 0x4f4fff00u) == 0x06060600u);
                break;
            default: require(false);
            }
        }
        // A fully enabled quad permutation stays within the current 2x2
        // pixel group. All other DPP modifiers and masked writes stay out.
        const bool permute = wqm && !pred.guarded() && ((i.op == O::VMovB32 && i.family == F::VOP1) ||
            (i.op == O::VSubF32 && i.family == F::VOP2)) &&
            i.wordCount == 2 && (i.rawWords[0] & 511u) == 250 &&
            (i.rawWords[1] & 0xffff0000u) == 0xff080000u &&
            i.source0.kind == K::VectorRegister && i.source0.dpp;
        const bool packed_abs = pixel_packed_abs(i);
        const bool select_mods = i.op == O::VCndmaskB32 && i.family == F::VOP3;
        require(i.unsupportedReason.empty() && !i.clampResult &&
                plain(i.destination,false,mods || med3,move_sdwa,mac64 || scaled_mad) &&
                (permute || plain(i.source0,mods || i.op == O::VLdexpF32 || select_mods || compare_mods ||
                                   PixelAbsExec::encoding(i),false,move_sdwa)) &&
                plain(i.source1,mods || select_mods || compare_mods || med_abs || med_neg || packed_abs) &&
                plain(i.source2,mods) && plain(i.source3));
        if (wqm_spill.cycle && wqm_spill.lower(program,i,pred,inputs,spills,body,require)) {
            pc += 4*i.wordCount;
            continue;
        }
        if (mask_loop && mask_loop->lower(i,pred,inputs,sm,body,read,require)) {
            if (pc == mask_loop->work.latch) {
                skip_until = pc+8; // the checked saved-set restore is part of the loop
                if (mask_loop->split_reg) {
                    retained_compare = skip_until;
                    retained_reg = *mask_loop->split_reg;
                }
                mask_loop.reset();
                uniform_values.clear();
                comparison.reset();
            }
            pc += 4*i.wordCount;
            continue;
        }
        const auto dst = physical(i.destination);
        auto constant = [](const RdnaOperand& op) {
            return op.kind == K::LiteralConstant || op.kind == K::IntegerInlineConstant ||
                   op.kind == K::FloatInlineConstant;
        };
        auto save = [&](std::string value) {
            // The pinned decoder maps s0..105 to SGPRs and s106:107 to VCC.
            const auto encoded = i.family == F::VOP3 ? i.rawWords[0] & 255u :
                                 i.family == F::VOP1 ? (i.rawWords[0] >> 17) & 255u :
                                                       (i.rawWords[0] >> 16) & 127u;
            require((i.destination.kind == K::ScalarRegister || i.destination.kind == K::VccLo ||
                     i.destination.kind == K::VccHi) && encoded == dst);
            pred.overwrite(dst,require);
            sm.define(dst,pred.guarded() ? ScalarOffset{} : scalar_result(sm,i));
            literals[dst] = std::move(value);
        };
        auto define = [&](const std::string& type, const std::string& value) {
            const auto name = "p" + std::to_string(pc);
            body += "    " + type + " " + name + " = " + value + ";\n";
            return name;
        };
        auto bits = [&](const RdnaOperand& operand) {
            auto value = read(operand);
            if (operand.dpp) {
                require(permute && &operand == &i.source0);
                quad = true;
                value = "quad_shuffle(" + value + ", ushort((" + std::to_string(operand.dppCtrl) +
                        "u >> (2u * lane)) & 3u))";
            }
            return value;
        };
        auto fp = [&](const RdnaOperand& operand) {
            std::string x = "as_type<float>(" + bits(operand) + ")";
            if (operand.absolute) x = "abs(" + x + ")";
            return operand.negate ? "-" + x : x;
        };
        auto emit_bits = [&](const std::string& value) {
            require(i.destination.kind == K::VectorRegister);
            const auto name = "r" + std::to_string(pc);
            body += "    uint " + name + " = " + value + ";\n";
            inputs.put(dst,name,require);
            if (pc < retained_end) retained_writes.set(dst,!sdwa);
            return name;
        };
        auto emit_float = [&](std::string value) {
            return emit_bits(float_result(i.destination,std::move(value)));
        };
        switch (i.op) {
        case O::SNop:
            require(i.family == F::SOPP && i.wordCount == 1 && (i.rawWords[0] & ~15u) == 0xbf800000u);
            break;
        case O::VNop:
            require(i.family == F::VOP1 && i.wordCount == 1 && i.rawWords[0] == 0x7e000000u);
            break;
        case O::SInstPrefetch:
            // The instruction cache hint has no shader-visible result.
            // Accept only the GFX10 immediate forms covered by this profile.
            require(i.family == F::SOPP && i.wordCount == 1 &&
                    (i.rawWords[0] & 0xfffffffcu) == 0xbfa00000u);
            break;
        case O::SMovB32:
            if (i.destination.kind != K::M0) {
                require(i.family == F::SOP1 && (i.rawWords[0] & 0xff80ff00u) == 0xbe800300u);
                save(read(i.source0));
                break;
            }
            require(!pred.guarded() && (i.rawWords[0] >> 8) == 0xbefc03 && result.m0 == 128);
            if (i.source0.kind != K::ScalarRegister || !sm.interpolation_input(i.source0.reg)) {
                require(!loop && !outer);
                relative.set(i,sm,read,require);
                break;
            }
            require(!relative.unused);
            relative = {}; // interpolation replaces any earlier index
            sm.descriptor_boundary(i.source0.reg);
            result.m0 = i.source0.reg;
            break;
        case O::SMovkI32:
            require(i.family == F::SOPK && i.wordCount == 1 && i.source0.kind == K::IntegerInlineConstant);
            save(read(i.source0));
            break;
        case O::SBrevB32:
            require(i.family == F::SOP1 && constant(i.source0));
            save("reverse_bits(" + read(i.source0) + ")");
            break;
        case O::SBfmB32: {
            require(i.family == F::SOP2 && constant(i.source0) && constant(i.source1));
            const auto mask = (1u << (i.source0.value & 31u)) - 1u;
            save(std::to_string(mask << (i.source1.value & 31u)) + "u");
            break;
        }
        case O::SGetpcB64: {
            const auto next = program_pc(request.base,program,pc,request.memory,"pixel");
            require(!pred.guarded() && !loop && i.family == F::SOP1 && i.wordCount == 1 &&
                    !i.sourceCount && i.destination.kind == K::ScalarRegister && dst < 106 &&
                    !(dst & 1) && i.rawWords[0] == (0xbe801f00u | (dst << 16)));
            for (unsigned n = 0; n < 2; ++n) {
                pred.overwrite(dst+n,require);
                literals[dst+n] = std::to_string(uint32_t(next.address >> (32*n))) + "u";
            }
            sm.program_pair(dst,next);
            relocation = {next,dst,pc+4};
            break;
        }
        case O::SAddU32: case O::SAddcU32: {
            require(!pred.guarded() && !loop && i.family == F::SOP2 && !i.is64Bit &&
                    relocation.match(i));
            const bool high = i.op == O::SAddcU32;
            save(std::to_string(high ? uint32_t(relocation.pointer.address >> 32) : relocation.low) + "u");
            pred.scc = relocation.carry ? "true" : "false";
            if (high) sm.program_pair(relocation.reg,relocation.pointer);
            break;
        }
        case O::SAddI32: case O::SSubI32: case O::SMulI32:
        case O::SAshrI32: case O::SLshl1AddU32:
        case O::SAndB32: case O::SOrB32: case O::SLshrB32: case O::SLshlB32: {
            // Unsigned operations preserve the low 32 bits on overflow.
            const bool addk = i.op == O::SAddI32 && i.family == F::SOPK && i.wordCount == 1 &&
                              physical(i.source0) == dst && i.source1.kind == K::IntegerInlineConstant;
            require((i.family == F::SOP2 || addk) && !i.is64Bit);
            if (i.op == O::SLshlB32 && constant(i.source0) && constant(i.source1)) {
                save(std::to_string(i.source0.value << (i.source1.value & 31u)) + "u");
                pred.scc = define("bool", literals[dst] + " != 0u");
                break;
            }
            auto scalar_operand = [&](const RdnaOperand& op) {
                if (op.kind != K::Scc) return read(op);
                require(i.op == O::SOrB32 && !pred.scc.empty());
                return "(" + pred.scc + " ? 1u : 0u)";
            };
            const auto x = scalar_operand(i.source0), y = scalar_operand(i.source1);
            const auto name = "s" + std::to_string(pc);
            std::string value;
            switch (i.op) {
            case O::SAddI32: value = x + " + " + y; break;
            case O::SSubI32: value = x + " - " + y; break;
            case O::SMulI32: value = x + " * " + y; break;
            case O::SAndB32: value = x + " & " + y; break;
            case O::SOrB32: value = x + " | " + y; break;
            case O::SAshrI32: value = "as_type<uint>(as_type<int>(" + x + ") >> (" + y + " & 31u))"; break;
            case O::SLshl1AddU32: value = "(" + x + " << 1u) + " + y; break;
            case O::SLshrB32: value = x + " >> (" + y + " & 31u)"; break;
            case O::SLshlB32: value = x + " << (" + y + " & 31u)"; break;
            default: require(false);
            }
            body += "    uint " + name + " = " + value + ";\n";
            save(name);
            // Signed add/sub set SCC on overflow. Multiplication preserves
            // SCC, and the logical operations set it on a nonzero result.
            if (i.op == O::SAddI32 || i.op == O::SSubI32) {
                const auto sign = (i.op == O::SAddI32 ? "~(" : "(") + x + " ^ " + y + ")";
                pred.scc = define("bool", "(" + sign + " & (" + x + " ^ " + name +
                                           ") & 0x80000000u) != 0u");
            } else if (i.op == O::SLshl1AddU32) {
                // Either the shift or the following unsigned add can carry.
                pred.scc = define("bool", "(" + x + " >> 31u) != 0u || " + name + " < " + y);
            } else if (i.op != O::SMulI32) {
                pred.scc = define("bool", name + " != 0u");
            }
            break;
        }
        case O::SBitcmp0B32: {
            const auto raw = i.rawWords[0];
            const auto index = (raw >> 8) & 255u;
            require(!loop && !outer && i.family == F::SOPC && i.wordCount == 1 && !i.is64Bit &&
                    i.sourceCount == 2 && raw >> 16 == 0xbf0c && i.destination.kind == K::Scc &&
                    i.source0.kind == K::ScalarRegister && i.source0.reg <= 105 &&
                    i.source0.reg == (raw & 255u) && i.source1.kind == K::IntegerInlineConstant &&
                    index >= 128 && index <= 208 &&
                    i.source1.value == (index <= 192 ? index-128u : 192u-index));
            // Capture the ready word now. A single clear bit proves neither
            // a whole-word zero nor a binding-time decision about a read.
            const auto mask = 1u << (i.source1.value & 31u);
            pred.scc = define("bool","(" + read(i.source0) + " & " + std::to_string(mask) + "u) == 0u");
            if (!pred.guarded() && literals[i.source0.reg].empty() && !request.memory.empty()) {
                bit_branch = pc+4;
                bit_mask = mask;
                bit_source = sm.value(i.source0.reg);
            }
            break;
        }
        case O::SCmpLgU64: {
            require(!loop && !outer && i.family == F::SOPC && i.wordCount == 1 &&
                    i.destination.kind == K::Scc && i.source1.kind == K::ScalarRegister);
            const auto a = pred.scalar_pair(i.source0,read,require);
            const auto b = pred.scalar_pair(i.source1,read,require);
            pred.scc = define("bool",a[0] + " != " + b[0] + " || " + a[1] + " != " + b[1]);
            break;
        }
        case O::SCmpEqI32: case O::SCmpLgI32: case O::SCmpLtI32:
        case O::SCmpLeI32: case O::SCmpGtI32: case O::SCmpGeI32:
        case O::SCmpEqU32: case O::SCmpLgU32: case O::SCmpLtU32:
        case O::SCmpLeU32: case O::SCmpGtU32: case O::SCmpGeU32:
            require((i.family == F::SOPC || i.family == F::SOPK) && i.destination.kind == K::Scc);
            if (constant(i.source0) && constant(i.source1) &&
                (i.op == O::SCmpEqI32 || i.op == O::SCmpEqU32 ||
                 i.op == O::SCmpLgI32 || i.op == O::SCmpLgU32)) {
                const bool equal = i.op == O::SCmpEqI32 || i.op == O::SCmpEqU32;
                pred.scc = (i.source0.value == i.source1.value) == equal ? "true" : "false";
            } else pred.scc = define("bool", Compare::integer(i.op,read(i.source0),read(i.source1)));
            if (!pred.guarded() && !loop && !outer && i.family == F::SOPC && i.wordCount == 1 &&
                (i.op == O::SCmpGtU32 || i.op == O::SCmpLgU32)) {
                const auto& zero = i.op == O::SCmpGtU32 ? i.source1 : i.source0;
                const auto& word = i.op == O::SCmpGtU32 ? i.source0 : i.source1;
                if (zero.kind == K::IntegerInlineConstant && !zero.value &&
                    (word.kind == K::ScalarRegister || word.kind == K::VccLo || word.kind == K::VccHi)) {
                    unsigned_bit = pred.scc;
                    unsigned_source = sm.value(physical(word));
                    if (request.linked && request.verified_draw && !request.memory.empty() &&
                        wqm && !coverage.empty && !mask_loop && !row && back_edges.empty() &&
                        !pending && choices.waiting.empty() && inputs.issued == inputs.retired &&
                        literals[106].empty() && !result.specialized() && controls.empty())
                        saved_word = PixelSavedVccWord::match(std::span(program.instructions).subspan(
                            &i-program.instructions.data()),sm,result.reads);
                }
            }
            break;
        case O::SCselectB32:
            require(i.family == F::SOP2 && !pred.scc.empty());
            save(define("uint", pred.scc + " ? " + read(i.source0) + " : " + read(i.source1)));
            break;
        case O::SOrn2B64: {
            require(i.family == F::SOP2 && i.wordCount == 1 &&
                    i.destination.kind == K::ScalarRegister &&
                    i.source0.kind == K::VccLo && i.source1.kind == K::ExecLo &&
                    !pred.guarded() && !loop && !coverage.empty);
            // VCC | ~EXEC equals VCC on every represented lane, including
            // WQM helpers. An expansion clears old masks before adding lanes.
            // Inactive bits are ones, so even uniform VCC cannot prove SCC
            // or a later VCCZ. Keep only the lane bit for either wave size.
            const auto vcc = pred.mask(i.source0,require);
            pred.write_pair(i.destination,{vcc.bit,false},sm,require);
            pred.scc.clear();
            break;
        }
        case O::SCselectB64: case O::SAndB64: case O::SOrB64: case O::SAndn2B64:
        case O::SNandB64: case O::SNorB64: case O::SXorB64: {
            require(i.family == F::SOP2);
            if (i.destination.kind == K::ExecLo) {
                if (i.op == O::SAndB64 && wqm_spill.filtered) {
                    require(clean_quad_entry && lane_width == 64);
                    wqm_spill.intersect(i,pred,require);
                    break;
                }
                if (i.op == O::SAndn2B64 && i.source0.kind == K::ExecLo && i.source1.kind == K::VccLo) {
                    require(wqm && saved != pred.none && !loop && !coverage.empty && i.wordCount == 1);
                    pred.filter(program,pc,i.source1,inputs,require);
                    skip_until = pc+8; // includes the checked EXECZ
                    break;
                }
                require(i.op == O::SAndn2B64 && pred.guarded() && pred.pair(i.source0) &&
                        physical(i.source0) == pred.regions.back().restore && i.source1.kind == K::ExecLo &&
                        (!pred.regions.back().target || pc == pred.regions.back().target));
                auto& arm = pred.regions.back();
                if (arm.first_wait.any()) {
                    require((arm.first_wait & arm.written).none());
                    sm.restore_pending(arm.first_wait);
                    pending = true;
                }
                pred.alternate(pc,0,inputs,require);
                pred.scc.clear();
                break;
            }
            if (abs_exec.filter && pc == abs_exec.filter) {
                // Outside narrowed EXEC, the comparison contributes zero
                // even if another lane took the arm. Never infer SCC here.
                const auto rejected = pred.mask(i.source1,require);
                coverage = abs_exec.exit;
                coverage.keep = define("bool","!(" + pred.active_lanes() + " && " + rejected.bit + ")");
                masks[saved] = {};
                pred.scc.clear();
                skip_until = pc+8;
                break;
            }
            if (coverage.match(program,i,pred,wqm)) {
                if (coverage.depth_only)
                    require(!pending && sm.pending_words().none() && choices.waiting.empty() &&
                            inputs.issued == inputs.retired);
                if (!wqm && !pending && back_edges.empty() && !pred.guarded() &&
                    choices.waiting.empty() && inputs.issued == inputs.retired)
                    dual_pair.filter(program,i,coverage);
                // The original EXEC copy describes coverage, even when WQM
                // has added helpers. Snapshot VCC before any aliasing write.
                require(pred.copies.empty() && !exports.seen && exec_spill.high == exec_spill.none &&
                        entry_spill.high == entry_spill.none);
                if (coverage.arm_filter) {
                    require(!loop);
                    coverage.keep = define("bool","!(" + pred.active_lanes() + ")");
                    pred.regions.back().discarded = true;
                    // Keep the saved pair protected but opaque across the
                    // join. SCC on the EXECZ bypass need not equal SCC1.
                    masks[saved] = {};
                    pred.scc.clear();
                    skip_until = pc+8;
                    break;
                }
                auto rejected = pred.mask(i.source1,require);
                if (coverage.scalar_filter) {
                    // SCbranchVccz already proved a uniform vote. Its snapshot
                    // survives the later VCC write. Bypassing leaves EXEC intact.
                    require(!loop);
                    coverage.keep = define("bool","!(" + pred.active_lanes() + " && " + rejected.bit + ")");
                    masks[saved] = {};
                    pred.scc.clear();
                    skip_until = pc+8; // join both paths at the actual restore
                    break;
                }
                // A scalar VCC definition shared by every invocation can
                // decide the first terminal WQM filter before any table
                // reads are issued. bind() rechecks the defining read first.
                if (wqm && !loop && !outer && !coverage.second_quad_filter &&
                    !coverage.immediate_restore && !pending && inputs.issued == inputs.retired &&
                    choices.waiting.empty() && !result.specialized() && comparison &&
                    i.source1.kind == K::VccLo && rejected.uniform && rejected.bit == comparison->bit &&
                    (coverage.bound_sample_pc = coverage.first_sample(program,pc+12)) != 0) {
                    const bool discard = comparison->source.specialize_compare_f32(
                        comparison->op,comparison->reg,result.reads,request.users,request.memory);
                    rejected.bit = discard ? "true" : "false";
                }
                const auto survives = "!(" + rejected.bit + ")";
                if (wqm && !loop && !outer) coverage.filter_wave(rejected);
                else coverage.wave = PixelPredicates::Activity::unresolved;
                if (coverage.second_quad_filter) {
                    require(!loop);
                    coverage.keep = define("bool",coverage.keep + " && " + survives);
                } else coverage.keep = define("bool",survives);
                uniform_values.clear();
                saved = pred.none;
                pred.write_pair(i.destination,{},sm,require);
                if (wqm) saved = dst; // protect the filtered pair until restore
                pred.scc = "true"; // the surviving arm was entered on SCC1
                skip_until = pc+12;
                if (!pending && inputs.issued == inputs.retired)
                    skip_until = coverage.live_start(program,skip_until);
                break;
            }
            const auto a = pred.mask(i.source0,require), b = pred.mask(i.source1,require);
            // A validated pair cancels itself across the whole wave, even
            // when its individual bits vary. Equal lane expressions alone
            // do not prove this for masks from different EXEC regions.
            if (i.op == O::SXorB64 && pred.pair(i.source0) && pred.pair(i.source1) &&
                physical(i.source0) == physical(i.source1)) {
                pred.write_pair(i.destination,{"false",true},sm,require);
                pred.scc = "false";
                break;
            }
            // NAND and NOR may set inactive bits. Their wave-wide zero flags
            // cannot be inferred from agreement across the active lanes.
            const bool invert = i.op == O::SNandB64 || i.op == O::SNorB64;
            const bool uniform = a.uniform && b.uniform && !invert;
            std::string value;
            if (i.op == O::SCselectB64) {
                require(!pred.scc.empty());
                if (pred.scc == "true" || pred.scc == "false") {
                    pred.write_pair(i.destination,pred.scc == "true" ? a : b,sm,require);
                    break;
                }
                value = pred.scc + " ? " + a.bit + " : " + b.bit;
            } else if (i.op == O::SXorB64) {
                value = a.bit + " != " + b.bit;
            } else if (invert) {
                value = "!(" + a.bit + (i.op == O::SNandB64 ? " && " : " || ") + b.bit + ")";
            } else {
                value = a.bit + (i.op == O::SAndB64 ? " && " : i.op == O::SOrB64 ? " || " : " && !") + b.bit;
            }
            const auto bit = define("bool", value);
            pred.write_pair(i.destination,{bit,uniform},sm,require);
            if (i.op != O::SCselectB64) pred.scc = uniform ? bit : "";
            break;
        }
        case O::SMovB64:
            require(i.family == F::SOP1);
            if (i.source0.kind == K::ExecLo) {
                if (wqm) {
                    require(saved != pred.none && !loop && !image_restore && !coverage.empty &&
                            entry_spill.high == entry_spill.none);
                    if (exec_spill.high != exec_spill.none)
                        require(exec_spill.between_stores() && exec_spill.copy == dst &&
                                pred.copies.empty() && !pred.guarded());
                    // Neither a lane predicate nor a wave-wide nonzero flag
                    // follows from copying a potentially narrowed mask.
                    pred.write_pair(i.destination,{},sm,require);
                    pred.copies.push_back({dst,pred.regions.size()});
                    break;
                }
                require(!pred.guarded() && saved == pred.none);
                pred.write_pair(i.destination,{"true",true},sm,require);
                saved = dst;
            } else if (i.destination.kind == K::ExecLo) {
                if (pred.local_copy()) {
                    const auto restore = pred.copies.back().restore_pc;
                    require(!restore || pc == restore);
                    require(i.rawWords[0] == (0xbefe0400u | pred.copies.back().pair));
                    if (pred.expanding) pred.restore_helpers(pc,inputs,body,require);
                    pred.copies.pop_back();
                    break;
                }
                if (pred.guarded()) {
                    const auto& region = pred.regions.back();
                    require(region.restore != pred.none && i.rawWords[0] == (0xbefe0400u | region.restore));
                    // On the bypass the original SGPRs survived. Neither
                    // definition is proven after reconvergence.
                    if (region.local_reload != pred.none)
                        for (unsigned n = 0; n < 4; ++n) sm.invalidate(region.local_reload+n);
                    // A full wait immediately after the restore drains both
                    // paths before any consumer can observe a local read.
                    if (region.full_wait_after_restore ||
                        (!wqm && back_edges.empty() && !pending && choices.waiting.empty() &&
                         pixel_outer_vm_wait(program,pc,pred,inputs))) inputs.wait(0);
                    else if (single_pair.drain && back_edges.empty() && !pending && choices.waiting.empty()) {
                        pixel_guarded_move(program,pc,pred,inputs);
                        pixel_sibling_save(program,pc,pred,inputs);
                    }
                    if (pc == retained_end) retained_pair = region.restore;
                    pred.join(pc,inputs,body,require);
                    if (pc != image_restore) break;
                    image_restore = 0;
                }
                require(saved != pred.none && i.rawWords[0] == (0xbefe0400u | saved));
                // WQM predicates may retain helper bits outside restored
                // EXEC. Their lane bits survive, but combining them with
                // EXEC no longer proves a wave-wide zero flag.
                if (wqm) for (auto& mask : masks) mask.uniform = false;
                exec_spill = {};
                wqm = false;
                masks[saved] = {"true",true};
                saved = pred.none;
            } else {
                pred.write_pair(i.destination,pred.mask(i.source0,require),sm,require);
            }
            break;
        case O::SWqmB64:
            require(i.rawWords[0] == 0xbefe0a7e && saved != pred.none);
            if (pred.guarded()) {
                require(wqm && clean_quad_entry);
                pred.expand(program,pc,inputs,require);
                break;
            }
            require(!wqm);
            // Values written before initial expansion need not exist on
            // helpers. Do not use them to reconstruct a later quad mask.
            clean_quad_entry = std::ranges::all_of(inputs.regs, [](const auto& v){ return v.empty(); }) &&
                               std::ranges::all_of(inputs.partial, [](unsigned n){ return !n; }) &&
                               pred.conditional.none();
            // Pre-WQM comparisons do not define bits for added helper lanes.
            masks = {};
            uniform_values.clear();
            pred.scc = "true";
            wqm = true;
            break;
        case O::SAndSaveexecB64: case O::SAndn1SaveexecB64: {
            require(i.family == F::SOP1);
            // Source may alias the saved pair. Snapshot it before invalidation.
            auto active = pred.mask(i.source0,require);
            if (i.op == O::SAndn1SaveexecB64) active.bit = pred.invert(active.bit);
            pred.write_pair(i.destination,{"true",!pred.narrowed()},sm,require);
            pred.scc = !pred.narrowed() && active.uniform ? active.bit : "";
            pred.enter(active.bit,pc,0,dst,inputs,require);
            break;
        }
        case O::SCbranchExecz: {
            if (!pred.guarded()) {
                // A represented fragment makes entry EXEC nonempty. WQM
                // only adds lanes, and every completed guard restored EXEC.
                // Do not infer this from a filtered mask or an individual
                // lane predicate. Fall through with all loads and waits intact.
                require(wqm && !coverage.empty && !loop && pred.local_copy() &&
                        i.family == F::SOPP && i.wordCount == 1 && i.branchTarget > pc+4);
                auto& copy = pred.copies.back();
                const auto* target = FindInstructionAtProgramCounter(program,i.branchTarget);
                require(!copy.restore_pc && target && target->wordCount == 1 &&
                        target->unsupportedReason.empty() && target->rawWords[0] == (0xbefe0400u | copy.pair));
                if (auto edge = back_edges.find(pc); edge != back_edges.end())
                    require(pred.checked_latch(program,pc,edge->second,i.branchTarget));
                copy.restore_pc = i.branchTarget;
                break;
            }
            // No wave reduction is needed when skipping directly to restore.
            // An empty EXEC then has exactly the same VGPR effects as no writes.
            auto& region = pred.regions.back();
            require(i.family == F::SOPP && region.restore != pred.none &&
                    pc == region.start+4 && i.branchTarget > pc);
            const auto* target = FindInstructionAtProgramCounter(program,i.branchTarget);
            pred.forward(pc,i.branchTarget,require);
            const bool alternate = target && !region.alternate && target->op == O::SAndn2B64 &&
                target->destination.kind == K::ExecLo && pred.pair(target->source0) &&
                physical(target->source0) == region.restore && target->source1.kind == K::ExecLo;
            // An inner EXECZ can converge on the exact outer restore.
            // Select inner VGPRs first. The bypassed save is never used
            // as the source of that restore, even if its words are reused.
            if (!alternate && target && pred.regions.size() > 1) {
                const auto& outer = pred.regions[pred.regions.size()-2];
                region.outer_restore = outer.restore != pred.none && outer.target == i.branchTarget &&
                    target->rawWords[0] == (0xbefe0400u | outer.restore);
            }
            if (!alternate && !region.outer_restore && single_pair.drain && back_edges.empty() &&
                !pending && choices.waiting.empty() && pixel_sibling_join(program,i,pred,inputs)) {
                region.outer_restore = true;
                post_word.remember(pred);
            }
            if (!alternate && !region.outer_restore) {
                const auto end = exec_restore_pc(program,i.branchTarget,region.restore,require);
                if (end != i.branchTarget) {
                    pred.forward(pc,end,require);
                    for (const auto& r : pred.regions) require(!r.target || end < r.target);
                    region.restore_pc = end;
                }
            }
            region.target = i.branchTarget;
            if (pred.activity() == PixelPredicates::Activity::inactive) skip_until = region.target;
            break;
        }
        case O::SBranch: {
            require(i.family == F::SOPP && i.branchTarget > pc &&
                    FindInstructionAtProgramCounter(program,i.branchTarget));
            if (pred.guarded() && pred.regions.back().restore == pred.none &&
                pred.regions.back().target == pc+4 && i.branchTarget > pc+4) {
                if (pred.regions.back().condition == "true") {
                    require(!pred.local_copy());
                    pred.regions.pop_back();
                    pred.forward(pc,i.branchTarget,require);
                    skip_until = i.branchTarget;
                } else pred.alternate(pc,i.branchTarget,inputs,require);
            } else {
                pred.forward(pc,i.branchTarget,require);
                skip_until = i.branchTarget;
            }
            break;
        }
        case O::SCbranchVccz: case O::SCbranchVccnz:
        case O::SCbranchScc0: case O::SCbranchScc1: {
            require(i.family == F::SOPP && i.branchTarget > pc &&
                    FindInstructionAtProgramCounter(program,i.branchTarget));
            if (wqm_spill.filtered) {
                wqm_spill.branch(i,pred,inputs,require);
                break;
            }
            const bool vcc = i.op == O::SCbranchVccz || i.op == O::SCbranchVccnz;
            if (i.op == O::SCbranchVccz && !arm_vote.empty()) {
                // EXECZ bypasses the entire arm when empty. Otherwise every
                // active lane (including helpers) sees the same loaded word,
                // so its comparison selects the correct VGPR path. Outside
                // the arm the outer join discards both paths' values.
                require(pred.regions.size() == 1 && pred.regions.front().start == complement_pc &&
                        i.branchTarget <= pred.regions.front().target && i.wordCount == 1 &&
                        i.rawWords[0] >> 16 == 0xbf86 && !(i.rawWords[0] & 0x8000u) &&
                        i.branchTarget == pc+4+4*(i.rawWords[0]&0xffffu) &&
                        masks[106].bit == arm_vote && choices.waiting.empty() && !pending &&
                        inputs.issued == inputs.retired);
                vote_join = i.branchTarget;
                pred.enter(arm_vote,pc,vote_join,pred.none,inputs,require);
                arm_vote.clear();
                break;
            }
            require(!vcc || masks[106].uniform);
            auto condition = vcc ? masks[106].bit : pred.scc;
            require(!condition.empty());
            if (saved_word && pc == saved_word->branch) {
                require(i.op == O::SCbranchVccnz && !pred.guarded() && !pred.narrowed() &&
                        masks[saved_word->pair].bit == condition && !pending &&
                        choices.waiting.empty() && inputs.issued == inputs.retired);
                if (saved_word->skip(result.reads,request)) skip_until = i.branchTarget;
                saved_word.reset();
                break;
            }
            if (saved_vote && (pc == saved_vote->first || pc == saved_vote->second)) {
                require(i.op == O::SCbranchVccz && !pred.guarded() && !pred.narrowed() &&
                        !pending && choices.waiting.empty() && inputs.issued == inputs.retired &&
                        masks[saved_vote->pair].bit == saved_vote->bit);
                if (pc == saved_vote->first) {
                    require(condition == saved_vote->bit);
                    if (saved_vote->select(result.reads,request)) break;
                    skip_until = i.branchTarget;
                } else {
                    // A true first vote covers every lane in unchanged EXEC.
                    // Intersecting it with EXEC cannot take the inner skip.
                    require(condition == pred.scc);
                }
                saved_vote.reset();
                break;
            }
            // Only the adjacent SCC0 can consume this bit test. A set bit
            // bypasses the entire arm. Fallthrough preserves entry EXEC
            // (including WQM helpers) and uses normal VMEM retirement.
            if (pc == bit_branch && i.op == O::SCbranchScc0 && bit_source.terms.size() == 1 &&
                !pred.guarded() && !loop && !outer && !coverage.empty && !pending &&
                inputs.issued == inputs.retired && choices.waiting.empty() && !result.specialized() &&
                i.branchTarget >= pc+12) {
                const auto* load = FindInstructionAtProgramCounter(program,pc+4);
                if (load && PixelScc::indexed_word(*load)) {
                    require(i.wordCount == 1 && i.rawWords[0] >> 16 == 0xbf84 &&
                            !(i.rawWords[0] & 0x8000u) && pc+4+4*(i.rawWords[0]&0xffffu) == i.branchTarget);
                    const auto src = bit_source.terms.front();
                    const bool skip = PixelScc::bit_set(src,bit_mask,result.reads,request.users,request.memory);
                    controls.push_back({src,skip,bit_mask});
                    if (skip) skip_until = i.branchTarget;
                    break;
                }
            }
            if (i.op == O::SCbranchScc0 && !pred.guarded() && !wqm && !loop && !outer && !row &&
                !mask_loop && !coverage.empty && controls.empty() && !result.specialized() &&
                inputs.issued == inputs.retired && choices.waiting.empty() && back_edges.size() == 1 &&
                signed_quad.skip(program,i,pred,sm,result.reads,request)) {
                controls.push_back({signed_quad.source,true,0,true});
                skip_until = signed_quad.exit;
                pred.scc = "false";
                break;
            }
            if (i.op == O::SCbranchScc0 && wqm && !pred.guarded() && !pending && !loop &&
                !outer && !row && !mask_loop && !coverage.empty && !result.specialized() &&
                controls.empty() && choices.waiting.empty() && inputs.issued == inputs.retired &&
                back_edges.size() == 1) {
                if (auto src = PixelSignedQuad264Empty::skip(program,i,pred,sm,result.reads,request)) {
                    controls.push_back({.source=*src,.nonzero=true,.signed_quad_264_empty=true});
                    skip_until = i.branchTarget;
                    pred.scc = "false";
                    break;
                }
            }
            // The emitted SSA name must still be the reaching SCC definition.
            // Follow exactly one edge, so skipped waits and writes have no effect.
            // Rebinding checks SCC decisions before floating VCC votes.
            // A prior vote could guard this source, so retain the symbolic
            // branch and reject the unresolved read in that order.
            if (i.op == O::SCbranchScc0 && condition == unsigned_bit &&
                unsigned_source.terms.size() == 1 && choices.waiting.empty() &&
                !pred.guarded() && !loop && !outer && !coverage.empty &&
                !result.specialized() && PixelScc::guards_read(program,i)) {
                const auto src = unsigned_source.terms.front();
                if ((src.op == ScalarOffset::user && src.value < request.users.size()) ||
                    (src.op == ScalarOffset::loaded && !request.memory.empty())) {
                    require(i.wordCount == 1 && i.rawWords[0] >> 16 == 0xbf84 &&
                            !(i.rawWords[0] & 0x8000u) && pc+4+4*(i.rawWords[0]&0xffffu) == i.branchTarget);
                    const bool active = PixelScc::evaluate(src,result.reads,request.users,request.memory);
                    controls.push_back({src,active});
                    if (!active) skip_until = i.branchTarget;
                    break;
                }
            }
            // A unique emitted bit identifies the reaching VCC writer.
            // Both ends must be on the nonempty entry path (or its WQM
            // expansion). A selected scalar edge changes no EXEC bits.
            if (choices.waiting.empty() && i.op == O::SCbranchVccz && comparison &&
                condition == comparison->bit &&
                !pred.guarded() && !loop && !outer && !coverage.empty) {
                const bool any = comparison->source.specialize_compare_f32(
                    comparison->op,comparison->reg,result.reads,request.users,request.memory);
                if (!any) skip_until = i.branchTarget;
                break;
            }
            if (i.op == O::SCbranchVccz && i.wordCount == 1 && i.branchTarget == pc+16 &&
                !pred.guarded() && !loop && !outer && !coverage.empty && !wqm &&
                pred.copies.empty() &&
                condition != "true" && condition != "false" &&
                choices.select(program,pc,condition,pred,sm,result,body,require)) {
                skip_until = pc+24;
                break;
            }
            require(choices.waiting.empty() || (pair_arm && i.op == O::SCbranchScc1 &&
                    pc == pair_compare.compare+16 && choices.waiting.size() == 4));
            if (i.op == O::SCbranchScc0 && condition == unsigned_bit && !pred.guarded() &&
                !pending && choices.waiting.empty() && inputs.issued == inputs.retired)
                taken_quad.branch(program,i,condition,unsigned_source);
            if (i.op == O::SCbranchVccnz || i.op == O::SCbranchScc1) condition = pred.invert(condition);
            pred.enter(condition,pc,i.branchTarget,pred.none,inputs,require);
            if (pred.activity() == PixelPredicates::Activity::inactive) skip_until = i.branchTarget;
            break;
        }
        case O::VInterpP1F32: case O::VInterpP2F32: case O::VInterpMovF32:
            if (i.op != O::VInterpMovF32)
                require(inputs.center < inputs.regs.size()-1 && !pred.conditional[inputs.center] &&
                        !pred.conditional[inputs.center+1]);
            inputs.interpolate(i,result,pred.guarded() ? 1+pred.regions.back().start : 0,require);
            break;
        case O::ImageGetResinfo:
            // The load binding proves only level zero. Check the reaching
            // definition before VDATA can overwrite the level register.
            require(!loop && !pred.narrowed());
            inputs.get(i.source0.reg,require);
            if (inputs.packed[i.source0.reg] != packed_zero)
                inputs.unsupported(i,"unproven mip zero for image query");
            inputs.image_dimensions(i,result,sm,[&](unsigned r, auto x) {
                inputs.put(r,std::move(x),require);
            },require);
            break;
        case O::ImageLoad: case O::TbufferLoadFormatX:
        case O::TbufferLoadFormatXy: case O::TbufferLoadFormatXyz: case O::TbufferLoadFormatXyzw:
        case O::BufferLoadDword: case O::BufferLoadDwordx2: case O::BufferLoadDwordx3:
        case O::BufferLoadDwordx4: case O::BufferLoadFormatX: case O::BufferLoadFormatXyzw: {
            auto get = [&](unsigned r){ return inputs.get(r,require); };
            auto put = [&](unsigned r, auto x){ inputs.put(r,std::move(x),require); };
            if (i.op == O::ImageLoad) inputs.image_load(i,result,body,sm,get,put,require,pred.active_lanes());
            else if (pc == late_descriptor.consumer)
                late_descriptor.consume(i,inputs,result,body,sm,get,put,require,pred.active_lanes());
            else inputs.buffer_load(i,result,body,sm,get,put,require,pred.active_lanes());
            break;
        }
        case O::ImageGather4Lz: case O::ImageGather4LzO:
        case O::ImageSample: case O::ImageSampleLz: case O::ImageSampleLzO:
            inputs.sample(i,result,body,wqm && !pred.narrowed(),sm,require,pred.active_lanes());
            break;
        case O::SLoadDword: case O::SLoadDwordx2: case O::SLoadDwordx4:
        case O::SLoadDwordx8: case O::SLoadDwordx16:
        case O::SBufferLoadDword: case O::SBufferLoadDwordx2: case O::SBufferLoadDwordx4:
        case O::SBufferLoadDwordx8: case O::SBufferLoadDwordx16:
            if (pred.activity() == PixelPredicates::Activity::active && wqm &&
                exec_spill.low != PixelExecSpill::none && dst <= saved && dst+i.dataDwordCount >= saved+2)
                saved = pred.none;
            if (dual || covered_word) {
                choices.covered(i,coverage.keep,request.linked ? &request : nullptr,pred,sm,result,body,require);
                comparison.reset();
            } else if (coverage.empty && coverage.wave == PixelPredicates::Activity::unresolved) {
                require(!loop && !outer && !row && choices.waiting.empty());
                choices.filtered(i,coverage.keep,request,pred,sm,result,body,require);
            } else if (cmpx_lt.load && pc == cmpx_lt.load) {
                require(!pending && choices.waiting.empty() && pred.regions.size() == 2);
                choices.covered(i,pred.active_lanes(),nullptr,pred,sm,result,body,require);
            } else if (!loop && !outer && !row && !mask_loop && !pending && !coverage.empty &&
                       !vote_join && !retained_end && back_edges.empty() && inputs.issued == inputs.retired &&
                       direct112.issue(program,i,pred,sm,result,choices,body,require)) {
                comparison.reset();
            } else if (i.op == O::SBufferLoadDwordx4 && complement_pc &&
                       (pred.regions.size() == 1 || (pc < vote_join && pred.regions.size() == 2 &&
                        pred.regions.back().target == vote_join)) &&
                       pred.regions.front().start == complement_pc &&
                       pred.activity() == PixelPredicates::Activity::unresolved) {
                choices.retained(program,i,pred,sm,result,body,require);
                if (pred.regions.size() == 1) retained_read = &i;
            } else if (!pending && !loop && !outer && !row && !mask_loop && choices.waiting.empty() &&
                       nested.issue(program,i,pred,sm,choices,body,require)) {
                comparison.reset();
            } else if (!loop && !outer && !row && !mask_loop && !pending && !coverage.empty &&
                       !vote_join && !retained_end && back_edges.empty() &&
                       (single_pair.issue(program,i,pred,sm,result,choices,body,require) ||
                        (single_pair.drain && !wqm && inputs.issued == inputs.retired &&
                         sibling_word.issue(program,i,pred,sm,result,choices,body,require)) ||
                        post_word.issue(program,i,pred,sm,result,choices,inputs,body,require))) {
                comparison.reset();
            } else if (!loop && !outer && !row && !mask_loop && !pending && !coverage.empty &&
                       !vote_join && !retained_end && back_edges.empty() &&
                       (eight.issue(program,i,pred,sm,result,choices,body,require) ||
                        direct_word.issue(program,i,pred,sm,result,choices,body,require) ||
                        (inputs.issued == inputs.retired &&
                         exec_quad.issue(program,i,pred,sm,result,choices,body,require)))) {
                comparison.reset();
            } else if (!loop && !outer && !row && !mask_loop && !pending && !coverage.empty &&
                       !vote_join && !retained_end && back_edges.empty() && inputs.issued == inputs.retired &&
                       multi_vote.issue(program,i,pred,sm,result,choices,body,require)) {
                comparison.reset();
            } else if (!loop && !outer && !row && !mask_loop && !pending && !coverage.empty &&
                       back_edges.empty() && choices.waiting.empty() && inputs.issued == inputs.retired &&
                       taken_quad.matches(program,i,pred,sm,result)) {
                choices.covered(i,pred.regions.front().condition,nullptr,pred,sm,result,body,require);
                comparison.reset();
            } else if (!pending && !loop && !outer && !row && !mask_loop && choices.waiting.empty() &&
                       inputs.issued == inputs.retired &&
                       ((wqm && !coverage.empty && back_edges.empty() &&
                         shared_sampler.issue(program,i,pred,sm,result,args,require)) ||
                        late_descriptor.issue(program,i,pred,back_edges.empty() ? ~0u : back_edges.begin()->first,
                                              sm,result,args,require))) {
                pending = true;
            } else if (!loop && !outer && !row && !mask_loop && !pending && !coverage.empty &&
                       !vote_join && !retained_end && back_edges.empty() && choices.waiting.empty() &&
                       inputs.issued == inputs.retired &&
                       ((wqm && (vcc_descriptor.issue(program,i,pred,sm,result,args,require) ||
                                 vcc_parent.issue(program,i,vcc_descriptor,pred,sm,result,args,require))) ||
                        pixel_exec_sampler_396(program,i,pred,sm,result,require))) {
                comparison.reset();
                pending = true;
            } else if (pixel_scalar_read(program,i,pred,sm,result,args,require)) {
                vcc_parent.commit(pc,result.reads.back(),pred,require);
                eight.commit(pc,result.reads.back(),pred,body,require);
                nested.commit(pc,result.reads.back(),pred,body,require);
                direct_word.commit(pc,result.reads.back(),pred,require);
                exec_quad.commit(pc,result.reads.back(),pred,require);
                pending = true;
            }
            break;
        case O::SWaitcnt:
            if (wqm_spill.filtered || wqm_spill.bypass.any()) {
                require(pending && choices.waiting.empty() && inputs.issued == inputs.retired &&
                        std::ranges::all_of(inputs.pending, [](unsigned n){ return !n; }));
                wqm_spill.wait(i,pred,sm,result.reads,require);
                pending = false;
                break;
            }
            if (!choices.waiting.empty() && !(i.rawWords[0] & 0x3f00u)) {
                for (const auto& word : choices.waiting) literals[word.dst] = word.name;
                choices.waiting.clear();
            }
            if (pending && !(i.rawWords[0] & 0x3f00u)) { // lgkmcnt(0)
                if (pred.activity() != PixelPredicates::Activity::active) {
                    // The VCC routes and local reloads drain only their own words.
                    // For an EXEC complement, re-arm the pending words at S_ANDN2.
                    // They stay pending past restore unless both arms wait.
                    require(pred.regions.size() == 1 ||
                            (vcc_parent.owner && vcc_descriptor.waiting.none() && pred.regions.size() == 2 &&
                             pred.regions.back().local_reload != pred.none));
                    auto& arm = pred.regions.back();
                    if (vcc_descriptor.waiting.any()) {
                        require(vcc_descriptor.waiting == sm.pending_words());
                        vcc_descriptor.waiting.reset();
                    } else if (arm.local_reload != pred.none) {
                        const auto words = sm.pending_words();
                        require(words == (std::bitset<108>(15) << arm.local_reload));
                    } else if (!arm.alternate) {
                        const auto* next = FindInstructionAtProgramCounter(program,arm.target);
                        require(arm.restore != pred.none && next && next->op == O::SAndn2B64 &&
                                next->destination.kind == K::ExecLo);
                        arm.first_wait = sm.pending_words();
                        require(arm.first_wait.any());
                    } else require(arm.first_wait.any());
                }
                sm.wait();
                pending = false;
            }
            inputs.wait((i.rawWords[0] & 15u) | ((i.rawWords[0] >> 10) & 48u));
            break;
        case O::VCvtOffF32I4: {
            const auto src = i.rawWords[0] & 511u;
            require(i.family == F::VOP1 && (src < 249 || src >= 255));
            emit_float("float(as_type<int>(" + read(i.source0) + " << 28u) >> 28u) * 0.0625f");
            break;
        }
        case O::VCvtF32Ubyte0: case O::VCvtF32Ubyte1:
        case O::VCvtF32Ubyte2: case O::VCvtF32Ubyte3: {
            const auto src = i.rawWords[0] & 511u;
            require(i.family == F::VOP1 && (src < 249 || src >= 255));
            const unsigned shift = i.op == O::VCvtF32Ubyte0 ? 0 : i.op == O::VCvtF32Ubyte1 ? 8 :
                                   i.op == O::VCvtF32Ubyte2 ? 16 : 24;
            emit_float("float((" + read(i.source0) + " >> " + std::to_string(shift) + "u) & 255u)");
            break;
        }
        case O::VCvtFlrI32F32:
            floor_convert = true;
            emit_bits(floor_i32(i,request.float_mode && (*request.float_mode & 0x10u),read,require));
            break;
        case O::VSinF32: case O::VCosF32:
        case O::VFloorF32: case O::VFractF32: case O::VRcpF32: case O::VRcpIflagF32:
        case O::VSqrtF32: case O::VRsqF32: case O::VLogF32: case O::VExpF32:
        case O::VCvtF32I32: case O::VCvtF32U32: case O::VCvtI32F32: case O::VCvtU32F32:
        case O::VRndneF32: case O::VTruncF32: case O::VCeilF32: {
            const auto src = i.rawWords[0] & 511u;
            require(i.family == F::VOP1 && (sdwa || src < 249 || src >= 255));
            if (sdwa && i.op == O::VFloorF32) {
                // The frontend flushes subnormal inputs, quiets NaNs and
                // maps either zero sign to +0 when scaling the result.
                const auto raw = read(i.source0);
                const auto magnitude = define("uint",raw + " & 0x7fffffffu");
                emit_bits(magnitude + " < 0x00800000u ? 0u : " + magnitude + " > 0x7f800000u ? (" +
                          raw + " | 0x00400000u) : " +
                          float_result(i.destination,"floor(as_type<float>(" + raw + "))"));
                break;
            }
            const auto x = fp(i.source0);
            switch (i.op) {
            case O::VSinF32: case O::VCosF32:
                turns = true;
                emit_bits("rdna_turn(" + read(i.source0) + (i.op == O::VCosF32 ? ", true)" : ", false)"));
                break;
            case O::VFloorF32: emit_float("floor(" + x + ")"); break;
            case O::VRndneF32: emit_float("rint(" + x + ")"); break;
            case O::VTruncF32: emit_float("trunc(" + x + ")"); break;
            case O::VCeilF32: emit_float("ceil(" + x + ")"); break;
            case O::VFractF32: emit_float(fract_f32(x)); break;
            // Match the vertex value path. Neither stage exposes exception flags.
            case O::VRcpF32: case O::VRcpIflagF32: {
                const auto name = emit_float("1.0f / " + x);
                if (i.op == O::VRcpF32 && !sdwa && !loop && !pred.narrowed() &&
                    i.source0.kind != K::VectorRegister)
                    uniform_values.insert(name);
                break;
            }
            case O::VSqrtF32: emit_float("sqrt(" + x + ")"); break;
            case O::VRsqF32: emit_float("rsqrt(" + x + ")"); break;
            case O::VLogF32: emit_float("log2(" + x + ")"); break;
            case O::VExpF32: emit_float("exp2(" + x + ")"); break;
            case O::VCvtF32I32: case O::VCvtF32U32: {
                auto value = read(i.source0);
                if (i.op == O::VCvtF32I32) value = "as_type<int>(" + value + ")";
                const auto name = emit_float("float(" + value + ")");
                if (!sdwa && !loop && !pred.narrowed() && i.source0.kind != K::VectorRegister)
                    uniform_values.insert(name);
                break;
            }
            // Match the frontend's saturating conversions. Keep NaNs and
            // values outside the integer range out of the Metal cast.
            case O::VCvtU32F32:
                emit_bits("!(" + x + " > 0.0f) ? 0u : " + x +
                          " >= 4294967296.0f ? 0xffffffffu : uint(" + x + ")");
                break;
            case O::VCvtI32F32: {
                const auto name = emit_bits(float_to_i32(x));
                // A conversion of one scalar word in a wave-uniform arm
                // has the same result in every currently active lane.
                if (!sdwa && !loop && !pred.narrowed() && i.source0.kind != K::VectorRegister)
                    uniform_values.insert(name);
                break;
            }
            default: require(false);
            }
            break;
        }
        case O::VCmpxGeU32: case O::VCmpxLtU32: case O::VCmpxNeU32: case O::VCmpxEqU32:
        case O::VCmpxLeF32: case O::VCmpxNeqF32: case O::VCmpxNgtF32:
        case O::VCmpxLtF32: case O::VCmpxGtF32: case O::VCmpxNleF32:
        case O::VCmpxNltF32: {
            if (i.op == O::VCmpxEqU32 && wqm_spill.filtered) {
                const auto bit = define("bool",exec_comparison(i,read,pred.compare_float,require));
                pred.enter(bit,pc,0,wqm_spill.filtered->copy.pair,inputs,require);
                break;
            }
            if (i.op == O::VCmpxLtF32 && !wqm && pred.guarded()) {
                require(!loop && !outer && !row && !mask_loop && back_edges.empty() &&
                        !pending && choices.waiting.empty() && sm.pending_words().none() &&
                        !coverage.empty && !exports.seen && inputs.issued == inputs.retired &&
                        exec_spill.high == exec_spill.none && entry_spill.high == entry_spill.none);
                if (exec_quad.owner && pred.regions.size() == 2)
                    pixel_nested_compare_764(program,i,exec_quad,request,pred,inputs,read,define,require);
                else cmpx_lt.enter(program,i,request,pred,inputs,read,define,require);
                skip_until = pc+8;
                break;
            }
            if (PixelAbsExec::encoding(i)) {
                require(!wqm && !loop && !outer && !pending && !coverage.empty && !exports.seen &&
                        inputs.issued == inputs.retired && exec_spill.high == exec_spill.none &&
                        entry_spill.high == entry_spill.none);
                const auto restore = abs_exec.validate(program,i,pred,require);
                pred.compare_float = true;
                const auto bit = define("bool","rdna_compare(" + fp_source_bits(i.source0,read(i.source0)) +
                                        ", " + read(i.source1) + ", 4u)");
                pred.enter(bit,pc,restore,saved,inputs,require);
                pred.regions.back().outer_restore = true;
                skip_until = pc+12;
                break;
            }
            require(!loop && wqm && saved != pred.none && !coverage.empty &&
                    inputs.issued == inputs.retired && exec_spill.high == exec_spill.none &&
                    entry_spill.high == entry_spill.none);
            if (i.op == O::VCmpxEqU32) require(i.source0.kind == K::IntegerInlineConstant);
            unsigned pair = saved, target;
            if (pc == retained_compare && i.op == O::VCmpxEqU32) {
                // The split captured this VGPR before the latch could overwrite
                // it. Select the comparison writes inside the retained set,
                // then join the loop's own writes at the same WQM restore.
                require(!pending && pred.copies.empty() && pred.regions.size() == 1 &&
                        i.source1.kind == K::VectorRegister && i.source1.reg == retained_reg);
                auto& arm = pred.regions.back();
                require(!arm.target && arm.restore != pred.none && arm.start+4 == pc);
                retained_writes.reset();
                retained_vcc.clear();
                retained_end = comparison_arm(program,i,arm.restore,require);
                arm.target = retained_end;
                const auto bit = define("bool",arm.condition + " && (" +
                    exec_comparison(i,read,pred.compare_float,require) + ")");
                pred.enter(bit,pc,retained_end,pred.none,inputs,require);
                skip_until = pc+8;
                break;
            }
            if (i.op == O::VCmpxNeqF32 && pred.copies.empty()) {
                // The immediately preceding join restored the complete quad.
                // Protect its snapshot across both arms, leaving the original
                // coverage save untouched. Lower both EXECZs normally.
                require(retained_end && pc == retained_end+4 && !pred.guarded() && !outer && !pending &&
                        retained_pair != saved && retained_pair <= 100 && !image_restore);
                PixelMaskLoop::check_complement(program,i,retained_pair,require);
                complement_pc = pc;
                require(!inputs.regs[i.source1.reg].empty());
                const auto bit = define("bool",exec_comparison(i,read,pred.compare_float,require));
                pred.enter(bit,pc,0,retained_pair,inputs,require);
                break;
            }
            if (i.op == O::VCmpxLtF32 && pred.copies.empty()) {
                require(clean_quad_entry && !outer && !row && !mask_loop && back_edges.empty() &&
                        !exports.seen && !pending && choices.waiting.empty() && sm.pending_words().none());
                coverage.terminal_compare(program,i,pred,require);
                coverage.keep = define("bool","!(" + exec_comparison(i,read,pred.compare_float,require) + ")");
                masks[saved] = {};
                pred.scc.clear();
                skip_until = coverage.immediate_restore;
                break;
            }
            if (pred.copies.empty()) {
                require(i.op == O::VCmpxNltF32 && !pred.guarded());
                target = image_restore = PixelCoverage::image_arm(program,i,saved,require);
            } else {
                require(pred.local_copy() && !pred.copies.back().restore_pc &&
                        (i.op != O::VCmpxNltF32 || i.wordCount == 2));
                pair = pred.copies.back().pair;
                target = comparison_arm(program,i,pair,require);
                // Transfer protection of both words to the new region.
                // Its join restores the incoming lanes without ending WQM.
                pred.copies.pop_back();
            }
            const auto bit = define("bool",exec_comparison(i,read,pred.compare_float,require));
            pred.enter(bit,pc,target,pair,inputs,require);
            const auto* wait = FindInstructionAtProgramCounter(program,target+4);
            pred.regions.back().full_wait_after_restore = wait && wait->rawWords[0] == 0xbf8c3f70u;
            skip_until = pc+4*(i.wordCount+1); // includes the checked EXECZ
            break;
        }
        case O::VCmpClassF32:
        case O::VCmpLtF32: case O::VCmpEqF32: case O::VCmpLeF32: case O::VCmpGtF32:
        case O::VCmpLgF32: case O::VCmpGeF32: case O::VCmpOF32: case O::VCmpUF32:
        case O::VCmpNgeF32: case O::VCmpNlgF32: case O::VCmpNgtF32: case O::VCmpNleF32:
        case O::VCmpNeqF32: case O::VCmpNltF32:
        case O::VCmpLtI32: case O::VCmpEqI32: case O::VCmpLeI32: case O::VCmpGtI32:
        case O::VCmpNeI32: case O::VCmpGeI32:
        case O::VCmpLtU32: case O::VCmpEqU32: case O::VCmpLeU32: case O::VCmpGtU32:
        case O::VCmpNeU32: case O::VCmpGeU32: {
            require(i.family == F::VOPC);
            const auto src = i.rawWords[0] & 511u;
            if (src == 249) {
                // Whole DWORD SDWA. S0 and S1 independently choose scalar sources.
                const auto mod = i.rawWords[1];
                require(i.wordCount == 2 && (mod & (compare_mods ? 0x4f4f0000u : 0x7f7f0000u)) == 0x06060000u &&
                        ((mod & 0x8000u) || !(mod & 0x7f00u)));
            } else require(src < 249 || src >= 255);
            const auto left = read(i.source0), right = read(i.source1);
            const auto a = fp_source_bits(i.source0,left), b = fp_source_bits(i.source1,right);
            const bool uniform = !pred.narrowed() &&
                ((uniform_source(i.source0,left) && uniform_source(i.source1,right)) ||
                 (uniform_prefix && !result.position && !loop && !outer && !pred.guarded()));
            std::string condition;
            if (i.op == O::VCmpClassF32) {
                require(i.opcodeId == 0x88);
                classify = true;
                condition = "rdna_class_f32(" + a + ", " + b + ")";
            } else if (i.opcodeId < 16) {
                pred.compare_float = true;
                condition = "rdna_compare(" + a + ", " + b + ", " + std::to_string(i.opcodeId) + "u)";
            } else condition = Compare::integer(i.op,a,b);
            pred.write_pair(i.destination,{define("bool",condition),uniform},sm,require);
            if (uniform && compare_mods && request.linked && request.verified_draw &&
                !request.memory.empty() && !pred.guarded() && !loop && !outer && !coverage.empty &&
                !pending && choices.waiting.empty() && !result.specialized() && literals[106].empty())
                saved_vote = PixelSavedVote::match(program,i,sm,result.reads,masks[dst].bit);
            // retained() checked a covered x4 and an immediate LGKM drain.
            // Require its very next instruction to compare one of those
            // published words against inline zero, with no SDWA modifiers.
            if (retained_read && pc == retained_read->programCounter+12 &&
                i.op == O::VCmpGtF32 && i.destination.kind == K::VccLo &&
                compare_mods && i.rawWords[0] == 0x7c0900f9u &&
                i.rawWords[1] == (0x86860000u | i.source0.reg) &&
                i.source0.kind == K::ScalarRegister && i.source0.reg >= retained_read->destination.reg &&
                i.source0.reg-retained_read->destination.reg < 4 &&
                i.source1.kind == K::IntegerInlineConstant && !i.source1.value &&
                choices.waiting.empty() && !literals[i.source0.reg].empty())
                arm_vote = masks[106].bit;
            if (pc < retained_end) retained_vcc = masks[106].bit;
            if (dst == 106) comparison.reset();
            if (uniform && i.destination.kind == K::VccLo && !request.memory.empty() &&
                !pred.guarded() && !loop && !coverage.empty && compare_mods &&
                (i.rawWords[1] & 0xffffff00u) == 0x86860000u &&
                (i.op == O::VCmpNeqF32 || i.op == O::VCmpGtF32)) {
                const bool neq = i.op == O::VCmpNeqF32;
                const auto& zero = neq ? i.source0 : i.source1;
                const auto& operand = neq ? i.source1 : i.source0;
                const auto op = neq ? ScalarCompare::zero_neq_src : ScalarCompare::src_gt_zero;
                // Other sources retain the symbolic guard. Once selected,
                // specialization still requires complete binding evidence.
                if (zero.kind == K::IntegerInlineConstant && !zero.value &&
                    operand.kind == K::ScalarRegister && literals[operand.reg].empty() &&
                    sm.supports_compare_f32(op,operand.reg,result.reads))
                    comparison.emplace(masks[106].bit,op,operand.reg,sm);
            }
            break;
        }
        case O::VCndmaskB32: {
            unsigned predicate = 106;
            if (i.family == F::VOP3) {
                require(!(i.rawWords[0] & 0xfc00u) && !(i.rawWords[1] & 0x80000000u) &&
                        pred.pair(i.source2));
                predicate = physical(i.source2);
            } else {
                require(i.family == F::VOP2);
                require((i.rawWords[0] & 511u) != 249 || sdwa);
            }
            require(predicate < masks.size() && !masks[predicate].bit.empty());
            uniform_prefix = uniform_prefix && masks[predicate].uniform;
            auto selected = [&](const RdnaOperand& op) {
                return fp_source_bits(op,read(op));
            };
            emit_bits("(" + masks[predicate].bit + ") ? " + selected(i.source1) + " : " + selected(i.source0));
            break;
        }
        case O::VMovrelsB32:
            require(!loop && !outer);
            emit_bits(relative.select(i,[&](unsigned n) { return inputs.get(n,require); },require));
            break;
        case O::VReadfirstlaneB32: {
            require(i.family == F::VOP1 && i.wordCount == 1 && i.source0.kind == K::VectorRegister);
            const auto x = read(i.source0);
            // A scalar branch can skip this whole arm. Within the arm,
            // EXEC must still cover all lanes that defined the value.
            if (pred.narrowed() || !uniform_values.contains(x))
                throw std::runtime_error("pixel first active lane requires a uniform source at byte " +
                                         std::to_string(pc));
            save(x);
            break;
        }
        case O::VWritelaneB32: case O::VReadlaneB32: {
            // Forward uniform spills only. Lanes 0..31 have the same identity
            // in wave32 and wave64. Never expose a partial spill as a VGPR.
            require(i.family == F::VOP3 && !(i.rawWords[0] & 0xff00u) && !(i.rawWords[1] >> 18) &&
                    i.source1.kind == K::IntegerInlineConstant);
            if (i.source1.value >= 32 && lane_width != 64)
                throw std::runtime_error("pixel lane requires wave size at byte " + std::to_string(pc));
            const bool write = i.op == O::VWritelaneB32;
            const auto& vgpr = write ? i.destination : i.source0;
            const auto reg = vgpr.reg;
            // Only position has a known, independent input component. Keep
            // interpolation pairs and unknown addressed slots reserved.
            require(vgpr.kind == K::VectorRegister && reg < inputs.regs.size() &&
                    (reg >= inputs.allocated || inputs.position[reg]) &&
                    inputs.regs[reg].empty() && !pred.conditional[reg] && !inputs.partial[reg] && !inputs.pending[reg]);
            require(i.source1.value < 64);
            const auto key = reg * 64 + i.source1.value;
            if (entry_spill.restoring != entry_spill.none) require(key == entry_spill.high);
            if (write) {
                require(i.source0.kind != K::VectorRegister);
                require(!exec_spill.contains(key) && !entry_spill.contains(key) && !wqm_spill.contains(key));
                // Other lanes retain their values. Only exact spill keys can
                // be reloaded until a full definition replaces the mixed VGPR.
                if (inputs.position[reg]) position_spilled[reg] = true;
                if (i.source0.kind == K::ExecHi || i.source0.kind == K::ExecLo) {
                    if (lane_width != 64)
                        throw std::runtime_error("direct EXEC spill requires wave size 64 at byte " + std::to_string(pc));
                    if (wqm) {
                        require(!loop && !outer && !mask_loop && !coverage.empty && !pred.expanding &&
                                entry_spill.high == entry_spill.none && !exec_spill.between_stores() &&
                                (saved != pred.none || exec_spill.low != exec_spill.none));
                        wqm_spill.store(i,key,require);
                        spills.erase(key);
                        break;
                    }
                    require(saved == pred.none);
                    if (i.source0.kind == K::ExecHi) {
                        require(entry_spill.high == entry_spill.none);
                        entry_spill.high = key;
                    } else {
                        require(entry_spill.high != entry_spill.none && entry_spill.high/64 == reg &&
                                entry_spill.low == entry_spill.none);
                        entry_spill.low = key;
                    }
                    spills.erase(key);
                } else if (saved != pred.none && i.source0.kind == K::ScalarRegister &&
                    (i.source0.reg & ~1u) == saved) {
                    if (exec_spill.between_stores() && exec_spill.copy != exec_spill.none)
                        require(wqm && pred.copies.size() == 1 && pred.local_copy() &&
                                pred.copies.back().pair == exec_spill.copy);
                    else
                        require(pred.copies.empty());
                    exec_spill.store(program,i,key,i.source0.reg,saved,require);
                    spills.erase(key);
                } else {
                    spills[key] = read(i.source0);
                }
            } else if (wqm_spill.contains(key)) {
                save({});
                wqm_spill.reload(i,key,pred,require);
            } else if (entry_spill.contains(key)) {
                require(lane_width == 64 && !wqm && saved == pred.none &&
                        i.destination.kind == K::ScalarRegister && dst < 102);
                if (key == entry_spill.low) {
                    require(entry_spill.restoring == entry_spill.none && !(dst & 1u));
                    entry_spill.restoring = dst;
                    save({});
                } else {
                    require(entry_spill.restoring != entry_spill.none && dst == entry_spill.restoring+1);
                    save({});
                    saved = entry_spill.restoring;
                    masks[saved] = {"true",true};
                    entry_spill = {};
                }
            } else if (exec_spill.contains(key)) {
                require(wqm && saved == pred.none && i.destination.kind == K::ScalarRegister);
                // save checks pending words and protects both halves of any
                // still-live EXEC copy before the outer pair is reconstructed.
                save({}); // invalidate ordinary scalar and mask definitions
                exec_spill.reload(key,dst,saved,require);
            } else {
                require(spills.contains(key));
                if (dst == saved && saved != pred.none) {
                    require(request.verified_draw && lane_width == 64 && wqm);
                    wqm_spill.displace(i,key,exec_spill,pred,require);
                    if (auto edge = back_edges.find(pc-4); edge != back_edges.end()) {
                        require(!loop && !outer && !mask_loop && !pred.guarded() && choices.waiting.empty());
                        save(spills.at(key));
                        wqm_spill.begin(program,pc-4,edge->second,key,pred,inputs,sm,spills,body,require);
                        break;
                    }
                }
                save(spills.at(key));
            }
            break;
        }
        case O::VMulU32U24: {
            // Address scale by 64. Only the low 24 bits participate.
            require(i.family == F::VOP2 && i.wordCount == 1 &&
                    (i.rawWords[0] & 0xfe0001ffu) == 0x160000c0u);
            inputs.aligned_64.insert(emit_bits("(" + read(i.source1) + " & 0xffffffu) * 64u"));
            break;
        }
        case O::VLshlrevB32: case O::VLshrrevB32: case O::VAshrrevI32: case O::VSubNcU32: {
            const auto src = i.rawWords[0] & 511u;
            require(i.family == F::VOP2 && (sdwa || src < 249 || src >= 255));
            const auto x = read(i.source0), y = read(i.source1);
            const auto count = "(" + x + " & 31u)";
            if (i.op == O::VSubNcU32) emit_bits(x + " - " + y);
            else if (i.op == O::VLshlrevB32) {
                const auto name = emit_bits(y + " << " + count);
                if (src == 128+6) inputs.aligned_64.insert(name); // inline shift by six
            }
            else if (i.op == O::VLshrrevB32) emit_bits(y + " >> " + count);
            else emit_bits("as_type<uint>(as_type<int>(" + y + ") >> " + count + ")");
            break;
        }
        case O::VOrB32:
            emit_bits(vector_or(i,read,require));
            break;
        case O::VXorB32: {
            const auto word = i.rawWords[0];
            require(i.family == F::VOP2 && i.opcodeId == 0x1d && (word >> 25) == 0x1d &&
                    i.sourceCount == 2 && !i.is64Bit && i.source2.kind == K::Unknown &&
                    i.source3.kind == K::Unknown && i.destination2.kind == K::Unknown &&
                    i.destination.kind == K::VectorRegister && dst == ((word >> 17) & 255u) &&
                    i.source1.kind == K::VectorRegister && i.source1.reg == ((word >> 9) & 255u));
            if (i.source0.kind == K::LiteralConstant) {
                require(i.wordCount == 2 && (word & 511u) == 255 && i.source0.value == i.rawWords[1]);
            } else if (i.source0.kind == K::VectorRegister) {
                require(i.wordCount == 1 && (word & 256u) && i.source0.reg == (word & 255u));
            } else {
                // Only a materialized VCC word is data. A comparison owns both
                // words and supplies just a per-lane condition.
                require(i.wordCount == 1 && (word & 511u) == 106 && i.source0.kind == K::VccLo &&
                        masks[106].bit.empty());
            }
            emit_bits(read(i.source0) + " ^ " + read(i.source1));
            break;
        }
        case O::VMinU32: case O::VMaxU32: case O::VMaxI32: case O::VAndB32: case O::VAddNcU32: {
            const auto src = i.rawWords[0] & 511u;
            require(i.family == F::VOP2 && (src < 249 || src >= 255));
            const auto x = read(i.source0), y = read(i.source1);
            if (i.op == O::VMinU32) emit_bits("min(" + x + ", " + y + ")");
            else if (i.op == O::VMaxU32) emit_bits("max(" + x + ", " + y + ")");
            else if (i.op == O::VMaxI32)
                emit_bits("as_type<uint>(max(as_type<int>(" + x + "), as_type<int>(" + y + ")))");
            else {
                const auto name = emit_bits(x + (i.op == O::VAndB32 ? " & " : " + ") + y);
                if (i.op == O::VAndB32 && src == 128+15 && inputs.aligned_64.contains(y))
                    inputs.zero_offsets.insert(name); // (n * 64) & 15
            }
            break;
        }
        case O::VAddcU32: {
            require(!pred.guarded() && plain_addc(i));
            const auto carry = pred.mask(i.source2,require);
            const auto bit = add_with_carry(read(i.source0),read(i.source1),carry.bit,
                [&](const std::string& expr) { return define("uint",expr); },emit_bits);
            // A lane carry does not prove a wave-wide branch condition.
            pred.write_pair(i.destination2,{bit,false},sm,require);
            break;
        }
        case O::VMadU64U32: {
            // A zero addend makes the 64-bit carry provably false. Both
            // source registers may overlap the pair receiving the product.
            require(!pred.guarded() && i.family == F::VOP3 && !(i.rawWords[0] & 0x8000u) &&
                    !(i.rawWords[1] >> 27) && i.source2.kind == K::IntegerInlineConstant &&
                    !i.source2.value && i.destination.kind == K::VectorRegister && dst < 255);
            const auto x = read(i.source0), y = read(i.source1);
            emit_bits(x + " * " + y);
            inputs.put(dst+1,define("uint","mulhi(" + x + ", " + y + ")"),require);
            pred.write_pair(i.destination2,{"false",true},sm,require);
            break;
        }
        case O::VLdexpF32:
            require(i.family == F::VOP3 && (i.rawWords[0] & 0xff00u) == 0x100u &&
                    !(i.rawWords[1] >> 18) && i.source0.kind == K::VectorRegister &&
                    i.source0.absolute && i.source1.kind == K::IntegerInlineConstant &&
                    (!request.float_mode || !(*request.float_mode & 0x33u)));
            scale_abs = true;
            emit_bits("rdna_ldexp_abs(" + read(i.source0) + ", " + std::to_string(i.source1.signedVal) + ")");
            break;
        case O::VMax3U32:
            require(i.family == F::VOP3 && !(i.rawWords[0] & 0xff00u) && !(i.rawWords[1] >> 27) &&
                    i.source0.kind == K::VectorRegister && i.source2.kind == K::VectorRegister &&
                    (i.source1.kind == K::VectorRegister || i.source1.kind == K::IntegerInlineConstant));
            emit_bits("max(max(" + read(i.source0) + ", " + read(i.source1) + "), " + read(i.source2) + ")");
            break;
        case O::VBfeU32: case O::VLshlAddU32: case O::VAddLshlU32: case O::VMulHiU32:
        case O::VAndOrB32: case O::VLshlOrB32:
        case O::VBfiB32: case O::VMulLoU32: case O::VAdd3U32: {
            require(i.family == F::VOP3 && !(i.rawWords[0] & 0xff00u) && !(i.rawWords[1] >> 27));
            const auto x = read(i.source0), y = read(i.source1);
            if (i.op == O::VMulLoU32 || i.op == O::VMulHiU32) {
                require(!(i.rawWords[1] >> 18));
                emit_bits(i.op == O::VMulLoU32 ? x + " * " + y : "mulhi(" + x + ", " + y + ")");
            } else if (i.op == O::VAdd3U32) {
                emit_bits(x + " + " + y + " + " + read(i.source2));
            } else if (i.op == O::VBfeU32) {
                // Logical shift zero-fills any field extending past bit 31.
                emit_bits("(" + x + " >> (" + y + " & 31u)) & ((1u << (" +
                          read(i.source2) + " & 31u)) - 1u)");
            } else if (i.op == O::VAddLshlU32) {
                emit_bits("(" + x + " + " + y + ") << (" + read(i.source2) + " & 31u)");
            } else if (i.op == O::VLshlAddU32) {
                const auto z = read(i.source2);
                const auto name = emit_bits("(" + x + " << (" + y + " & 31u)) + " + z);
                if (!loop && !pred.narrowed() && uniform_source(i.source0,x) &&
                    uniform_source(i.source1,y) && uniform_source(i.source2,z))
                    uniform_values.insert(name);
            } else {
                emit_bits(vector_logic3(i.op,x,y,read(i.source2)));
            }
            break;
        }
        case O::VMed3F32: {
            require(med3 && (i.rawWords[0] & 0x7f00u) == (med_abs ? 0x0200u : 0u) &&
                    (i.rawWords[1] >> 27) == (med_neg ? 2u << 2 : 0u) &&
                    i.destination.clamp == bool(i.rawWords[0] & 0x8000u));
            median = true;
            auto middle = read(i.source1);
            // Apply the source modifier before ordering, preserving NaN payloads.
            if (med_abs) middle = "(" + middle + " & 0x7fffffffu)";
            if (med_neg) middle = "(" + middle + " ^ 0x80000000u)";
            const auto value = "med3_bits(" + read(i.source0) + ", " + middle + ", " + read(i.source2) + ")";
            if (i.destination.clamp) emit_float("as_type<float>(" + value + ")");
            else emit_bits(value);
            break;
        }
        case O::VMin3F32: case O::VMax3F32: {
            // fp applies per-source ABS before NEG. Bits 27:28 select output scaling.
            require(i.family == F::VOP3 && !(i.rawWords[0] & 0xf800u) && !(i.rawWords[1] & 0x18000000u));
            if (i.rawWords[1] >> 29)
                require(i.op == O::VMin3F32 && i.wordCount == 2 && i.source0.kind == K::VectorRegister &&
                        i.source1.kind == K::VectorRegister && i.source2.kind == K::VectorRegister);
            const std::string fn = i.op == O::VMin3F32 ? "fmin" : "fmax";
            emit_float(fn + "(" + fn + "(" + fp(i.source0) + ", " + fp(i.source1) + "), " + fp(i.source2) + ")");
            break;
        }
        case O::VAddF32: case O::VSubF32: case O::VSubrevF32:
        case O::VMinF32: case O::VMaxF32: case O::VMulF32: case O::VMacF32:
        case O::VMadF32: case O::VFmaF32: case O::VMadmkF32: case O::VMadakF32: {
            const auto src = i.rawWords[0] & 511u;
            if (mac64) {
                // MAC reads its old destination. LLVM fills unused SRC2 with
                // inline zero (128); captured binaries also encode field zero.
                const auto unused = (i.rawWords[1] >> 18) & 511u;
                require(!(i.rawWords[0] & 0x7c00u) && !(i.rawWords[1] & 0x80000000u) &&
                        (unused == 0 || unused == 128));
            } else if (mad) {
                require(i.family == F::VOP3 && !(i.rawWords[0] & 0x7800u) &&
                        (scaled_mad || !(i.rawWords[1] & 0x18000000u)));
            } else {
                require(i.family == F::VOP2 && (sdwa || permute || src < 249 || src >= 255));
            }
            require(i.destination.kind == K::VectorRegister);
            const auto x = fp(i.source0), y = fp(i.source1);
            std::string value;
            switch (i.op) {
            case O::VAddF32: value = x + " + " + y; break;
            case O::VSubF32: value = x + " - " + y; break;
            case O::VSubrevF32: value = y + " - " + x; break;
            case O::VMinF32: value = "fmin(" + x + ", " + y + ")"; break;
            case O::VMaxF32: value = "fmax(" + x + ", " + y + ")"; break;
            case O::VMulF32: value = x + " * " + y; break;
            default: {
                const auto z = fp(i.op == O::VMacF32 ? i.destination : i.source2);
                // AnyPS5 maps fused and separate MAC/MK/AK to the same
                // opcodes; use the GFX10 encoding to preserve rounding.
                const bool fused = i.op == O::VFmaF32 || (!mad && (i.opcodeId & 255u) >= 0x2b);
                value = fused ? "fma(" + x + ", " + y + ", " + z + ")" :
                                x + " * " + y + " + " + z;
                break;
            }
            }
            // Capture sources before an overlapping subtraction replaces them.
            const bool uniform = i.op == O::VSubF32 && !sdwa && !permute && !loop &&
                !pred.narrowed() && uniform_source(i.source0,read(i.source0)) &&
                uniform_source(i.source1,read(i.source1));
            const auto name = emit_float(value);
            if (uniform) uniform_values.insert(name);
            break;
        }
        case O::VCvtPknormU16F32: case O::VCvtPknormI16F32:
        case O::VCvtPkU16U32: case O::VCvtPkI16I32: {
            require(i.family == F::VOP3 && !(i.rawWords[0] & 0xff00u) && !(i.rawWords[1] >> 18));
            const unsigned mode = i.op == O::VCvtPknormU16F32 ? 5 : i.op == O::VCvtPknormI16F32 ? 6 :
                                  i.op == O::VCvtPkU16U32 ? 7 : 8;
            if (constant(i.source0) && constant(i.source1)) {
                const auto lo = pack_constant(mode,i.source0.value);
                const auto hi = pack_constant(mode,i.source1.value);
                emit_bits(std::to_string(lo | (hi << 16)) + "u");
                inputs.packed[dst] = mode;
                break;
            }
            auto lane = [&](const RdnaOperand& src) -> std::string {
                const auto x = read(src);
                if (mode == 7) return "min(" + x + ", 65535u)";
                if (mode == 8) return "(as_type<uint>(clamp(as_type<int>(" + x + "), -32768, 32767)) & 65535u)";
                norm = true;
                return "pack_norm(" + x + (mode == 6 ? ", true)" : ", false)");
            };
            emit_bits(lane(i.source0) + " | (" + lane(i.source1) + " << 16)");
            inputs.packed[dst] = mode;
            break;
        }
        case O::VCvtF32F16: {
            require(i.family == F::VOP1 && i.wordCount == 1 && i.source0.kind == K::VectorRegister);
            unpack = true;
            const bool flush = request.float_mode && !(*request.float_mode & 0x40u);
            emit_bits("rdna_half_low(" + read(i.source0) + (flush ? ", true)" : ", false)"));
            break;
        }
        case O::VCubeidF32: case O::VCubescF32: case O::VCubetcF32: case O::VCubemaF32: {
            require(i.family == F::VOP3 && !(i.rawWords[0] & 0xf800u) && !(i.rawWords[1] & 0x18000000u) &&
                    (!request.float_mode || !(*request.float_mode & 3u)));
            const auto arg = [&](const RdnaOperand& a){ return fp_source_bits(a,read(a)); };
            cube = true;
            emit_bits(cube_expr(i.op,arg(i.source0),arg(i.source1),arg(i.source2)));
            break;
        }
        case O::VMovB32: case O::VBfrevB32: case O::VCvtPkrtzF16F32: {
            require(i.destination.kind == K::VectorRegister);
            const auto src = i.rawWords[0] & 511u;
            const bool simple = src < 249 || src >= 255; // no SDWA/DPP extensions
            if (move_sdwa) {
                const auto name = emit_bits(sdwa_move(i,read,require));
                // Partial writes can retain bits of the old lane value.
                if (!loop && !pred.narrowed() && i.destination.sdwaSel == 6 &&
                    i.source0.kind != K::VectorRegister) uniform_values.insert(name);
                break;
            }
            unsigned kind = 0;
            std::string value = bits(i.source0);
            if (i.op == O::VCvtPkrtzF16F32) {
                // The integer RTZ helper preserves half subnormals. Require
                // that behavior for the new form on a linked draw.
                if (packed_abs) require(request.float_mode ? (*request.float_mode & 0x80u) : !request.linked);
                require(packed_abs || (i.family == F::VOP2 && simple) ||
                        (i.family == F::VOP3 && (i.rawWords[0] >> 8) == 0xd52f00u &&
                         !(i.rawWords[1] >> 18)));
                const auto high = fp_source_bits(i.source1,read(i.source1));
                value = "pack_rtz(" + value + ") | (pack_rtz(" + high + ") << 16)";
                pack = true;
                kind = 4;
            } else {
                require(i.family == F::VOP1 && (simple || permute));
                if (i.op == O::VBfrevB32) value = "reverse_bits(" + value + ")";
                else if (i.source0.kind == K::VectorRegister) kind = inputs.packed.at(i.source0.reg);
                else if (constant(i.source0) && i.source0.value == 0) kind = packed_zero;
            }
            const auto name = emit_bits(value);
            if (i.op == O::VMovB32 && simple && !loop && !pred.narrowed() &&
                uniform_source(i.source0,value)) uniform_values.insert(name);
            if (i.op == O::VMovB32 && simple && (src == 128 || inputs.zero_offsets.contains(value)))
                inputs.zero_offsets.insert(name);
            inputs.packed[dst] = kind;
            break;
        }
        case O::Exp:
            require(saved == pred.none && !wqm && entry_spill.high == entry_spill.none &&
                    (!pending || (signed_quad.terminal && pc == signed_quad.terminal)));
            if (coverage.empty && !exports.seen)
                body += "    if (!" + coverage.keep + ") discard_fragment();\n";
            if (coverage.depth_only) {
                // Both terminal edges are proven. Consume DONE here and
                // delegate the MRTZ payload, source and routing checks to
                // the same raw-only path as leading depth plus color.
                require(!exports.seen && pc+12 == coverage.empty && i.exportIsLast && i.exportTarget == 8);
                auto payload = i;
                payload.exportIsLast = false;
                exports.emit(payload,request,inputs.packed,result,body,read);
                exports.done = true;
            } else exports.emit(i,request,inputs.packed,result,body,read);
            break;
        case O::SEndpgm:
            require(!relative.unused);
            require(!coverage.empty || pc+4 == coverage.empty);
            exports.finish(request,pc);
            require(i.rawWords[0] == 0xbf810000u);
            ended = true;
            break;
        default: require(false);
        }
        pc += 4*i.wordCount;
    } catch (const ScalarMemory::DataflowError&) {
        throw std::runtime_error("unsupported pixel scalar dataflow at byte " + std::to_string(pc) +
                                 " (RDNA op " + std::to_string(opcode) + ")");
    }
    require(choices.waiting.empty());
    require(!nested.owner && !direct_word.owner && !exec_quad.owner);
    require(!vcc_descriptor.join && vcc_descriptor.waiting.none() && !vcc_parent.owner);
    require(!eight.owner && !eight.second);
    choices.validate(result,require);
    require(!wqm_spill.live());
    require(ended && !mask_loop && !loop && !outer && !pred.guarded() && entry_spill.high == entry_spill.none);
    result.source = "#include <metal_stdlib>\nusing namespace metal;\n";
    if (pred.compare_float) result.source += Compare::float_msl;
    if (classify) result.source += Compare::class_msl;
    if (turns) result.source += turns_msl;
    if (unpack) result.source += half_input_msl;
    if (floor_convert) result.source += floor_i32_msl;
    if (scale_abs) result.source += ldexp_msl;
    if (cube) result.source += cube_msl;
    // Order numeric bit patterns with -0 below +0. Like the pinned
    // frontend, select the smallest numeric operand when any is NaN.
    if (median) result.source += R"(
inline uint med3_key(uint x) {
    return (x & 0x80000000u) ? ~x : x ^ 0x80000000u;
}
inline uint med3_bits(uint a, uint b, uint c) {
    bool na = (a & 0x7fffffffu) > 0x7f800000u;
    bool nb = (b & 0x7fffffffu) > 0x7f800000u;
    bool nc = (c & 0x7fffffffu) > 0x7f800000u;
    uint lo = nb || (!na && med3_key(a) < med3_key(b)) ? a : b;
    if (na || nb || nc)
        return nc || (!(na && nb) && med3_key(lo) < med3_key(c)) ? lo : c;
    uint hi = lo == a ? b : a;
    return med3_key(c) < med3_key(lo) ? lo : (med3_key(c) > med3_key(hi) ? hi : c);
}
)";
    // RTZ saturates finite overflow to the largest finite half. Preserve
    // signed zero, infinities and the high payload bits of quieted NaNs.
    if (pack) result.source += R"(
inline uint pack_rtz(uint bits) {
    uint sign = (bits >> 16) & 0x8000u;
    uint e = (bits >> 23) & 255u;
    uint m = bits & 0x7fffffu;
    if (e == 255u) return sign | 0x7c00u | (m ? 0x200u | (m >> 13) : 0u);
    if (e > 142u) return sign | 0x7bffu;
    if (e >= 113u) return sign | ((e-112u) << 10) | (m >> 13);
    if (e < 103u) return sign;
    return sign | ((m | 0x800000u) >> (126u-e));
}
)";
    // A rounded FP32 product can land on a false half-way tie. FMA
    // recovers the sign of its exact residual before ties-to-even rounding.
    if (norm) result.source += R"(
inline uint pack_norm(uint bits, bool snorm) {
    float x = as_type<float>(bits);
    if (isnan(x) || (!snorm && x < 0.0f)) return 0u;
    float a = min(abs(x), 1.0f);
    float scale = snorm ? 32767.0f : 65535.0f;
    float p = a * scale;
    float residual = fma(a, scale, -p);
    float lo = floor(p);
    uint v = uint(p - lo == 0.5f && residual != 0.0f ?
                  lo + (residual > 0.0f ? 1.0f : 0.0f) : rint(p));
    return (x < 0.0f ? 0u - v : v) & 65535u;
}
)";
    inputs.finish(result,request,args,require);
    if (result.user_words) {
        // An initialized prefix must be supplied by the caller. Never
        // alias its Metal buffer with a scalar-memory read.
        require(result.user_words <= result.m0);
        while (std::ranges::any_of(result.reads, [&](const auto& r){ return r.slot == result.user_slot; }))
            ++result.user_slot;
        require(result.user_slot < 31);
        if (!args.empty()) args += ", ";
        args += "constant uint* user_data [[buffer(" + std::to_string(result.user_slot) + ")]]";
    }
    inputs.buffers(result,args,body,require);
    if (output) {
        require(result.reads.empty() && result.buffers.empty() && result.samples.empty() && !result.user_words);
        if (!args.empty()) args += ", ";
        args += output->argument();
    }
    if (quad) {
        if (!args.empty()) args += ", ";
        args += "uint lane [[thread_index_in_quadgroup]]";
    }
    result.source += "struct ArchivePixelOut {\n" + exports.fields + "};\n"
                     "fragment ArchivePixelOut archive_pixel(" + args + ") {\n"
                     "    #pragma clang fp contract(off)\n    ArchivePixelOut out;\n" + body +
                     "    return out;\n}\n";
    return {std::move(result),std::move(controls)};
}

inline PixelStage pixel_msl(const ShaderRecompiler::RdnaProgram& program, unsigned formats) {
    PixelRequest request;
    request.formats = formats;
    return pixel_msl(program,request);
}
}
