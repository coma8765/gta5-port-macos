#pragma once
#include "archive_pixel_loop.hpp"
#include <optional>

namespace archive_graphics {

// A lane either leaves the work set and stays in the saved set (CMPX),
// leaves both sets (ANDN2), or returns with the counter advanced. The
// saved set is restored inside a second, unchanged whole-quad snapshot.
struct PixelMaskLoop {
    using O = ShaderRecompiler::RdnaOpcode;
    using K = ShaderRecompiler::RdnaOperandKind;
    using F = ShaderRecompiler::RdnaInstructionFamily;
    using Inst = ShaderRecompiler::RdnaInstruction;
    using Program = ShaderRecompiler::RdnaProgram;
    PixelLoop work;
    std::vector<PixelLoop> nested;
    unsigned gate{}, split{}, remove{}, limit{}, pair{};
    std::string kept;
    std::optional<unsigned> split_reg;

    static bool increment(const Inst& i, unsigned counter) {
        return i.op == O::SAddI32 && i.family == F::SOP2 && i.wordCount == 1 &&
               PixelLoop::scalar(i.source0) == counter && PixelLoop::scalar(i.destination) == counter &&
               i.source1.kind == K::IntegerInlineConstant && i.source1.value == 1;
    }

    // Scalar-only control inside the work set must terminate even with
    // empty EXEC. Require properly nested post-tests with fresh zero seeds,
    // one increment outside any child, and no SCC writes after the test.
    static bool counted(std::vector<PixelLoop>& nested, const Program& program,
                        const Inst& edge, unsigned minimum) {
        const unsigned first = edge.branchTarget, last = edge.programCounter;
        if (first < minimum || first >= last || edge.wordCount != 1 || nested.size() >= 2 ||
            edge.family != F::SOPP || !edge.unsupportedReason.empty()) return false;
        for (const auto& child : nested) if (first >= child.entry) return false;
        PixelLoop range;
        range.entry = first;
        range.latch = last;
        range.post = true;
        range.prefix = "loop" + std::to_string(first);
        const Inst *step = nullptr, *test = nullptr;
        for (const auto& i : program.instructions) {
            if (i.programCounter < first || i.programCounter >= last) continue;
            if (i.destination.kind == K::VectorRegister) {
                if (i.destination.reg >= range.writes.size()) return false;
                range.writes.set(i.destination.reg);
                continue;
            }
            if (test) return false;
            if (!nested.empty() && i.programCounter >= nested.front().entry &&
                i.programCounter <= nested.front().latch) continue;
            if (i.op == O::SCmpLtI32) {
                if (i.family != F::SOPC || i.wordCount != 1 || i.source1.kind != K::IntegerInlineConstant ||
                    i.source1.value > 64) return false;
                test = &i;
            }
        }
        if (!test || !FindInstructionAtProgramCounter(program,first)) return false;
        range.counter = PixelLoop::scalar(test->source0);
        if (range.counter >= 108) return false;
        for (const auto& i : program.instructions) {
            const auto pc = i.programCounter;
            if (pc < first || pc >= last) continue;
            const unsigned r = PixelLoop::scalar(i.destination);
            if (r >= 108) continue;
            if (r != range.counter) range.scratch.set(r);
            else {
                if (step || !increment(i,r)) return false;
                for (const auto& child : nested) if (pc >= child.entry && pc <= child.latch) return false;
                step = &i;
            }
        }
        if (!step || step->programCounter >= test->programCounter) return false;
        nested.push_back(range);
        return true;
    }

    // In the retained arm EXEC stays fixed. Admit exactly two nested
    // post-tests, with no waits or other control inside either range.
    // Beginning the outer range invalidates every scalar written inside,
    // so the inner zero seed must be supplied anew on every outer trip.
    static bool retained_pair(std::vector<PixelLoop>& nested, const Program& program,
                              unsigned first, unsigned last) {
        for (const auto& i : program.instructions) {
            const auto pc = i.programCounter;
            if (pc < first || pc > last) continue;
            if (i.op == O::SCbranchScc1) {
                if (!counted(nested,program,i,first)) return false;
            } else if (!retained_effect(i) || i.op == O::SWaitcnt) return false;
        }
        return nested.size() == 2 && nested.back().entry == first && nested.back().latch == last;
    }

    // Both retained post-tests run at least once on fallthrough. A unique
    // literal move anywhere in the pair therefore writes the same bits on
    // the final trip. Reuse only those bits, never a loop-local expression.
    // branch() already marked the SGPR written for invalidation at the join.
    static void retained_literals(const Program& program, const PixelLoop& outer, PixelPredicates& pred) {
        std::bitset<108> seen;
        for (const auto& i : program.instructions) {
            if (i.programCounter < outer.entry || i.programCounter >= outer.latch) continue;
            const unsigned r = PixelLoop::scalar(i.destination);
            if (r >= 106 || !outer.scratch[r]) continue;
            if (seen[r]) pred.literals[r].clear();
            else if (i.op == O::SMovB32 && i.family == F::SOP1 && i.wordCount == 2 &&
                     i.source0.kind == K::LiteralConstant && i.rawWords[1] == i.source0.value &&
                     i.rawWords[0] == (0xbe8003ffu | (r << 16)))
                pred.literals[r] = std::to_string(i.source0.value) + "u";
            seen.set(r);
        }
    }

    static bool lower_counted(std::vector<PixelLoop>& nested, unsigned pc, PixelPredicates& pred,
                              PixelInputs& inputs, ScalarMemory& sm, std::string& body, auto require) {
        for (auto& range : nested) {
            if (pc == range.entry) {
                require(pred.literals[range.counter] == "0u");
                range.begin(pred,inputs,sm,body,require);
            }
            if (pc == range.latch) {
                range.branch(pc,pred,inputs,sm,body,require);
                return true;
            }
        }
        return false;
    }

    bool match(const Program& program, unsigned start, unsigned end, const PixelPredicates& pred) {
        if (start >= end || pred.copies.size() != 2 || !pred.local_copy() || pred.copies.front().restore_pc ||
            pred.copies.back().restore_pc || !pred.checked_latch(program,start,end,end+4)) return false;
        pair = pred.copies.back().pair;
        work.entry = start;
        work.latch = end;
        work.prefix = "mask" + std::to_string(start);
        kept = work.prefix + "Kept";
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        auto one = [&](unsigned pc, O op) {
            auto i = at(pc);
            return i && i->op == op && i->wordCount == 1 && i->unsupportedReason.empty();
        };
        auto exits = [&](unsigned pc, O op) { return one(pc,op) && at(pc)->branchTarget == end+4; };
        if (!exits(start,O::SCbranchExecz) || !one(end+4,O::SMovB64) ||
            at(end+4)->rawWords[0] != (0xbefe0400u | pair) || at(end)->branchTarget != start) return false;
        unsigned pc = start+4;
        auto moves = [&] {
            while (pc < end && one(pc,O::VMovB32)) {
                const auto& i = *at(pc);
                if (i.destination.kind != K::VectorRegister || i.destination.reg >= 256 ||
                    (i.source0.kind != K::IntegerInlineConstant && i.source0.kind != K::FloatInlineConstant))
                    return false;
                work.writes.set(i.destination.reg);
                pc += 4;
            }
            return true;
        };
        if (!moves() || !one(pc,O::SCmpLtI32)) return false;
        const auto& cmp = *at(pc);
        work.counter = PixelLoop::scalar(cmp.source0);
        limit = cmp.source1.value;
        if (cmp.family != F::SOPC || work.counter >= 106 || pred.literals[work.counter] != "0u" ||
            cmp.source1.kind != K::IntegerInlineConstant || limit > 64) return false;
        pc += 4;
        if (!moves() || !one(pc,O::SCselectB64)) return false;
        const auto& select = *at(pc);
        if (select.destination.kind != K::VccLo || select.source0.kind != K::ExecLo ||
            select.source1.kind != K::IntegerInlineConstant || select.source1.value) return false;
        pc += 4;
        if (!moves() || !one(pc,O::SOrn2B64) || !one(pc+4,O::SMovB64) ||
            !one(pc+8,O::SAndB64) || !one(pc+12,O::SAndB64) ||
            !exits(pc+16,O::SCbranchVccz) || pc+16 >= end) return false;
        const auto& orn = *at(pc);
        const unsigned tmp = PixelLoop::scalar(orn.destination);
        const auto& copy = *at(pc+4);
        const auto& intersect = *at(pc+8);
        const auto& active = *at(pc+12);
        if (!pred.pair(orn.destination) || tmp >= 106 || tmp == (work.counter & ~1u) ||
            orn.source0.kind != K::VccLo || orn.source1.kind != K::ExecLo ||
            copy.destination.kind != K::VccLo || PixelLoop::scalar(copy.source0) != tmp ||
            PixelLoop::scalar(intersect.destination) != pair || PixelLoop::scalar(intersect.source0) != pair ||
            PixelLoop::scalar(intersect.source1) != tmp || active.destination.kind != K::ExecLo ||
            active.source0.kind != K::ExecLo || PixelLoop::scalar(active.source1) != tmp) return false;
        gate = pc+16;
        for (unsigned r : {tmp,tmp+1,106u,107u}) work.scratch.set(r);
        if (end < gate+32) return false;
        remove = end-20;
        // Emit the increment after the latch move, so require a constant
        // move independent of the updated scalar state.
        if (at(end-4)->source0.kind != K::IntegerInlineConstant ||
            !one(remove,O::SAndn2B64) || !one(remove+4,O::SAddI32) ||
            !increment(*at(remove+4),work.counter) || !one(remove+8,O::SAndn2B64)) return false;
        const auto& drop = *at(remove);
        const auto& update = *at(remove+8);
        if (drop.destination.kind != K::ExecLo || drop.source0.kind != K::ExecLo ||
            drop.source1.kind != K::VccLo || PixelLoop::scalar(update.destination) != pair ||
            PixelLoop::scalar(update.source0) != pair || update.source1.kind != K::VccLo) return false;

        bool compared = false;
        for (const auto& i : program.instructions) {
            pc = i.programCounter;
            if (pc <= gate || pc >= end) continue;
            if (!i.unsupportedReason.empty() || i.source0.dpp || i.source0.dpp8) return false;
            if (pc >= remove && pc != end-4) continue;
            if (!i.wordCount || pc+4*i.wordCount > (pc < remove ? remove : end)) return false;
            switch (i.op) {
            case O::SWaitcnt:
                // The first trip drains the entry queue. No memory issue
                // is admitted here, so any further drain is redundant.
                if (!limit || pc != gate+4 || i.rawWords[0] != 0xbf8cc07fu) return false;
                break;
            case O::SMovB32: case O::SAddI32: case O::SMulI32: {
                const auto r = PixelLoop::scalar(i.destination);
                if (r >= 108 || r == work.counter || (r & ~1u) == pair) return false;
                work.scratch.set(r);
                if (r >= 106) compared = false;
                break;
            }
            case O::SCmpLtI32: break;
            case O::SCbranchScc1:
                if (split || compared || !counted(nested,program,i,gate+4)) return false;
                break;
            case O::VCmpGtF32: case O::VCmpLtF32:
                if (i.family != F::VOPC || i.destination.kind != K::VccLo) return false;
                compared = true;
                break;
            case O::VCmpxEqU32:
                if (split || i.family != F::VOPC || i.wordCount != 1 ||
                    i.destination.kind != K::ExecLo || i.source0.kind != K::IntegerInlineConstant ||
                    i.source1.kind != K::VectorRegister || !exits(pc+4,O::SCbranchExecz)) return false;
                split = pc;
                compared = false;
                break;
            case O::SCbranchExecz:
                if (!split || pc != split+4) return false;
                break;
            default:
                if (i.op == O::VCndmaskB32) {
                    if (!compared || i.family != F::VOP2) return false;
                } else if (!arithmetic(i.op)) return false;
                if (i.destination.kind != K::VectorRegister || i.destination.reg >= 256) return false;
                work.writes.set(i.destination.reg);
                break;
            }
        }
        return split && split+4 < remove && compared;
    }

    static bool arithmetic(O op) {
        switch (op) {
        case O::VMovB32: case O::VSubrevF32: case O::VMulF32: case O::VMacF32:
        case O::VSqrtF32: case O::VCvtF32I32: case O::VAddF32: case O::VMadF32:
        case O::VSinF32: case O::VCosF32: case O::VSubF32: case O::VMadakF32:
        case O::VMadmkF32: case O::VMinF32: case O::VMaxF32:
            return true;
        default: return false;
        }
    }

    // EXECZ must land on saved_quad & ~EXEC. The complementary path
    // in turn skips only to an exact restore of that same snapshot.
    static void check_complement(const Program& program, const Inst& i, unsigned pair, auto require) {
        using ShaderRecompiler::FindInstructionAtProgramCounter;
        require(i.family == F::VOPC && i.wordCount == 1 && i.opcodeId == 0x1d &&
                i.destination.kind == K::ExecLo && i.source0.kind == K::IntegerInlineConstant &&
                !i.source0.value && i.source1.kind == K::VectorRegister && i.source1.reg < 256 &&
                i.rawWords[0] == (0x7c3a0080u | (unsigned(i.source1.reg) << 9)));
        auto target = [&](unsigned pc) {
            const auto* branch = FindInstructionAtProgramCounter(program,pc);
            require(branch && branch->op == O::SCbranchExecz && branch->family == F::SOPP &&
                    branch->wordCount == 1 && branch->unsupportedReason.empty() &&
                    (branch->rawWords[0] >> 16) == 0xbf88 && branch->branchTarget > pc+4 &&
                    branch->branchTarget == pc+4+4*int16_t(branch->rawWords[0]));
            const auto* dest = FindInstructionAtProgramCounter(program,branch->branchTarget);
            require(dest && dest->wordCount == 1 && dest->unsupportedReason.empty());
            return dest;
        };
        const auto* other = target(i.programCounter+4);
        require(other->op == O::SAndn2B64 && other->rawWords[0] == (0x8afe7e00u | pair));
        const auto* restore = target(other->programCounter+4);
        require(restore->op == O::SMovB64 && restore->rawWords[0] == (0xbefe0400u | pair));
    }

    static bool retained_rsq(const Inst& i) {
        const auto r = i.source0.reg;
        return i.op == O::VRsqF32 && i.family == F::VOP1 && i.wordCount == 1 &&
               i.source0.kind == K::VectorRegister && r < 256 &&
               i.destination.kind == K::VectorRegister && i.destination.reg == r &&
               i.rawWords[0] == (0x7e005d00u | (r << 17) | r);
    }

    static bool retained_lt(const Inst& i) {
        const auto r = i.source1.reg;
        return i.op == O::VCmpLtF32 && i.family == F::VOPC && i.wordCount == 1 &&
               i.opcodeId == 1 && i.sourceCount == 2 && i.destination.kind == K::VccLo &&
               i.source0.kind == K::IntegerInlineConstant && i.source0.value == 0 &&
               i.source1.kind == K::VectorRegister && r < 256 &&
               i.rawWords[0] == (0x7c020080u | (r << 9));
    }

    static bool retained_select(const Inst& i) {
        const auto r = i.source1.reg, dst = i.destination.reg;
        const auto fallback = i.rawWords[0] & 511u;
        const bool zero = fallback == 128 && i.source0.kind == K::IntegerInlineConstant &&
                          i.source0.value == 0;
        const bool minus_one = fallback == 243 && i.source0.kind == K::FloatInlineConstant &&
                               i.source0.value == 0xbf800000u;
        return i.op == O::VCndmaskB32 && i.family == F::VOP2 && i.wordCount == 1 &&
               i.opcodeId == 1 && i.sourceCount == 2 && (zero || minus_one) &&
               i.source2.kind == K::Unknown && i.source3.kind == K::Unknown &&
               i.destination2.kind == K::Unknown &&
               i.source1.kind == K::VectorRegister && r < 256 &&
               i.destination.kind == K::VectorRegister && dst < 256 &&
               i.rawWords[0] == (0x02000000u | fallback | (dst << 17) | (r << 9));
    }

    // EXECZ may skip this entire arm. Only lane-local arithmetic, a
    // redundant drain and scalar scratch invalidated at the join are safe.
    static bool retained_effect(const Inst& i) {
        switch (i.op) {
        case O::SWaitcnt: return i.rawWords[0] == 0xbf8cc07fu;
        case O::SMovB32: case O::SAddI32: case O::SMulI32: case O::SCmpLtI32: return true;
        default: return arithmetic(i.op) && i.destination.kind == K::VectorRegister;
        }
    }

    void begin(PixelPredicates& pred, PixelInputs& inputs, ScalarMemory& sm,
               std::string& body, auto require) {
        body += "    bool " + kept + " = false;\n";
        work.begin(pred,inputs,sm,body,require);
        pred.scc.clear();
    }

    // Return true for operations consumed here. Arithmetic and the first
    // wait use the ordinary lowering, including its operand and queue checks.
    bool lower(const Inst& i, PixelPredicates& pred, PixelInputs& inputs, ScalarMemory& sm,
               std::string& body, auto read, auto require) {
        const auto pc = i.programCounter;
        if (lower_counted(nested,pc,pred,inputs,sm,body,require)) return true;
        if (pc < gate) return i.op != O::VMovB32;
        if (pc == gate) {
            // At the limit VCC = ~EXEC. VCCZ can go either way, but
            // EXEC is now empty. The fallthrough only drains an already
            // drained queue, runs finite scalar scratch work and reaches
            // the CMPX empty exit. Never expose its SCC or scratch values.
            body += "        if (" + work.prefix + " >= " + std::to_string(limit) + "u) {\n";
            work.transfer(inputs,body,!limit,require);
            body += "            break;\n        }\n";
            return true;
        }
        if (pc == split) {
            // Require a fresh definition on this trip, including helpers.
            // An initial carried value can predate whole-quad expansion.
            const auto r = i.source1.reg;
            if (limit && r < work.writes.size() && work.writes[r] && !inputs.regs[r].empty() &&
                inputs.regs[r] != work.carried(r)) split_reg = r;
            body += "        if (" + read(i.source0) + " != " + read(i.source1) + ") {\n";
            work.transfer(inputs,body,limit != 0,require);
            body += "            " + kept + " = true;\n            break;\n        }\n";
            return true;
        }
        if (pc == split+4) return true;
        if (pc < remove || pc == work.latch-4) return false;
        if (pc == remove) {
            const auto& bit = pred.masks[106].bit;
            require(!bit.empty());
            body += "        if (" + bit + ") {\n";
            work.transfer(inputs,body,false,require);
            body += "            break;\n        }\n";
        }
        if (pc == work.latch) {
            work.transfer(inputs,body,false,require);
            body += "        ++" + work.prefix + ";\n    }\n";
            for (unsigned r = 0; r < work.writes.size(); ++r) if (work.writes[r]) {
                inputs.packed[r] = 0;
                inputs.regs[r] = work.defined[r] ? work.carried(r) : "";
                pred.conditional.set(r,!work.defined[r]);
            }
            for (unsigned r = 0; r < work.scratch.size(); ++r) if (work.scratch[r] || r == work.counter) {
                pred.overwrite(r,require);
                sm.invalidate(r);
            }
            pred.scc.clear();
            const auto outer_pair = pred.copies.front().pair;
            pred.copies.clear();
            pred.masks[pair] = {kept,false};
            pred.enter(kept,pc+4,0,outer_pair,inputs,require);
        }
        return true;
    }
};
}
