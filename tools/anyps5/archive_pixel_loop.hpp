#pragma once
#include "archive_pixel_float_loop.hpp"
#include "archive_pixel_predicates.hpp"
#include <charconv>
#include <map>
#include <optional>

namespace archive_graphics {

// A single-entry, straight-line induction loop. Only an invariant limit
// and a unit step are accepted. The code generator reuses the ordinary
// instruction lowering once, with a mutable variable per carried VGPR.
struct PixelLoop {
    using Inst = ShaderRecompiler::RdnaInstruction;
    using O = ShaderRecompiler::RdnaOpcode;
    using K = ShaderRecompiler::RdnaOperandKind;
    static constexpr unsigned none = PixelPredicates::none;
    unsigned entry{}, latch{}, exit_test{}, compare{}, counter = none, copy = none;
    unsigned limit_reg = none;
    bool post{};
    std::bitset<108> scratch;
    std::bitset<256> writes, defined;
    std::string prefix;

    static auto edges(const ShaderRecompiler::RdnaProgram& program) {
        std::map<unsigned,unsigned> back;
        for (const auto& i : program.instructions) {
            if ((i.op == O::SBranch || i.op == O::SCbranchScc1) && i.branchTarget < i.programCounter) {
                auto [it,added] = back.emplace(i.branchTarget,i.programCounter);
                if (!added) it->second = 0; // two latches need a more general CFG
            }
        }
        return back;
    }

    static unsigned scalar(const ShaderRecompiler::RdnaOperand& x) {
        if (x.kind == K::VccLo || x.kind == K::VccHi ||
            (x.kind == K::ScalarRegister && x.reg < 106)) return PixelPredicates::physical(x);
        return none;
    }

    // Check one candidate interval, from the comparison through the latch.
    // Caller supplies the reaching seed and must prove single entry. This
    // does not authorize lowering or validate the resource views.
    static PixelFloatPreflight float_bound(std::span<const Inst> code, const Inst& seed,
                                           const PixelFloatBound& proof, const ScalarMemory& sm,
                                           std::span<const Read> reads, const PixelRequest& request) {
        auto check = [](bool ok) { if (!ok) throw ScalarMemory::DataflowError(); };
        check(code.size() >= 8);
        const auto& edge = code.back();
        using F = ShaderRecompiler::RdnaInstructionFamily;
        check(code[1].family == F::SOPP && code[1].wordCount == 1 &&
              code[1].op == O::SCbranchVccz && edge.programCounter <= UINT32_MAX-4 &&
              code[1].branchTarget == edge.programCounter+4 && edge.family == F::SOPP &&
              edge.wordCount == 1 && edge.op == O::SBranch &&
              edge.branchTarget == code.front().programCounter);
        uint64_t pc = code.front().programCounter;
        for (const auto& i : code) {
            check(i.programCounter == pc && i.wordCount && i.unsupportedReason.empty());
            pc += 4*i.wordCount;
        }
        const Inst* step = nullptr;
        unsigned index = 256, weight = 256;
        bool image = false, drained = false;
        for (const auto& i : code.subspan(2,code.size()-3)) {
            if (i.op == O::SWaitcnt) {
                check(image && !drained && i.rawWords[0] == 0xbf8c3f70u);
                drained = true;
                continue;
            }
            const unsigned dst = i.destination.reg;
            check(i.destination.kind == K::VectorRegister && dst < 256);
            // No intervening consumer, including between the two issues.
            check(!image || drained);
            if (weight != 256 && !image) {
                // Match the plain VMEM forms. TFE can append a status
                // DWORD beyond the decoded component range.
                check(i.op == O::ImageLoad && i.family == F::MIMG && i.wordCount == 2 &&
                      (i.rawWords[0] & ~0xf00u) == 0xf0000008u && !(i.rawWords[1] >> 21) &&
                      i.source0.kind == K::VectorRegister &&
                      !i.imageNsaDwordCount && i.imageAddressComponents == 2 &&
                      i.source0.reg < 255 && weight != i.source0.reg && weight != i.source0.reg+1 &&
                      i.imageDimension == ShaderRecompiler::RdnaImageDimension::Dim2D &&
                      i.dataDwordCount && i.dataDwordCount <= 4 && dst+i.dataDwordCount <= 256);
                for (auto r : {weight,unsigned(seed.destination.reg)})
                    check(r < dst || r >= dst+i.dataDwordCount);
                image = true;
                continue;
            }
            if (dst == seed.destination.reg) {
                check(!step && !image);
                step = &i; // maximum verifies the exact in-place add
                continue;
            }
            if (drained) {
                check(i.op == O::VMacF32);
            } else if (i.op == O::BufferLoadFormatX) {
                // Consume the converted index before defining the result.
                check(i.family == F::MUBUF && i.wordCount == 2 && !(i.rawWords[1] & 0x00e00000u) &&
                      index < 256 && i.source0.kind == K::VectorRegister &&
                      i.source0.reg == index && i.idxen && !i.offen && i.dataDwordCount == 1);
                weight = dst;
            } else if (i.op == O::VCvtU32F32) {
                check(index == 256);
                index = dst;
            } else {
                check(dst != index && (i.op == O::VMinF32 || i.op == O::VMaxF32 ||
                      i.op == O::VAddF32 || i.op == O::VCvtI32F32));
            }
        }
        check(step && drained);
        return {proof.source,proof.maximum(seed,code.front(),*step,sm,reads,request)};
    }

    bool match(const ShaderRecompiler::RdnaProgram& program, unsigned start, unsigned end,
               const PixelPredicates& pred, std::optional<unsigned> zeroed = {}) {
        using namespace ShaderRecompiler;
        const auto* edge = FindInstructionAtProgramCounter(program,end);
        if (!edge || !edge->unsupportedReason.empty() || edge->wordCount != 1 ||
            !FindInstructionAtProgramCounter(program,end+4)) return false;
        post = edge->op == O::SCbranchScc1;
        // A scalar arm selects whole waves. Keep both the header and
        // latch inside that arm, without crossing an EXEC restore or join.
        if (pred.guarded() && (!post || pred.regions.size() != 1 ||
            pred.regions.back().restore != none || end >= pred.regions.back().target ||
            pred.local_copy() || pred.expanding)) return false;
        const bool arm = zeroed.has_value() || pred.guarded();
        bool sampled = false;
        entry = start;
        latch = end;
        prefix = "loop" + std::to_string(start);
        const Inst *step = nullptr, *move = nullptr, *test = nullptr;
        bool mask_result = false;
        for (auto at = start; at < end;) {
            const auto* p = FindInstructionAtProgramCounter(program,at);
            if (!p || !p->wordCount || !p->unsupportedReason.empty() || p->wordCount > (end-at)/4)
                return false;
            const auto& i = *p;
            at += 4*i.wordCount;
            switch (i.op) {
            case O::VCosF32: case O::VSinF32: case O::VFloorF32: case O::VFractF32:
            case O::VRcpF32: case O::VLogF32: case O::VSubF32:
            case O::VMadmkF32: case O::VMadakF32:
                if (!arm) return false;
                [[fallthrough]];
            case O::VMovB32: case O::VMulF32: case O::VAddF32: case O::VMadF32:
            case O::VMacF32: case O::VFmaF32: case O::VExpF32: case O::VSqrtF32:
            case O::VCvtF32I32: case O::VCvtF32U32: case O::VLshrrevB32: case O::VAddNcU32:
            case O::VCndmaskB32: case O::ImageLoad:
            case O::ImageSample: case O::ImageSampleLz: {
                if (i.destination.kind != K::VectorRegister || i.source0.dpp || i.source0.dpp8)
                    return false;
                if (i.op == O::ImageLoad && (!post || arm)) return false;
                const bool sample = i.op == O::ImageSample || i.op == O::ImageSampleLz;
                if (sample) {
                    if (arm) {
                        if (i.imageSampleFlags != RdnaImageSampleFlagLevelZero) return false;
                    } else if (post || !exit_test) return false;
                    sampled = true;
                }
                const unsigned count = i.op == O::ImageLoad || sample ? i.dataDwordCount : 1u;
                if (!count || i.destination.reg+count > writes.size()) return false;
                for (unsigned n = 0; n < count; ++n) writes.set(i.destination.reg+n);
                break;
            }
            case O::VCmpGtF32: case O::VCmpLtF32: case O::SAndB64: {
                // Kill both halves on entry and exit. A read of a previous
                // iteration's mask must fail before the local definition.
                if (!arm || test || !pred.pair(i.destination)) return false;
                const auto n = scalar(i.destination);
                scratch.set(n);
                scratch.set(n+1);
                mask_result = false;
                break;
            }
            case O::SBfmB32:
                if (!arm || scalar(i.destination) == none ||
                    i.source0.kind != K::IntegerInlineConstant ||
                    i.source1.kind != K::IntegerInlineConstant) return false;
                scratch.set(scalar(i.destination));
                break;
            case O::SWaitcnt:
                // No scalar loads inside. A prior load can be drained only
                // in the unconditional prefix, before an exit test.
                if (exit_test && i.rawWords[0] != 0xbf8c3f70u) return false;
                break;
            case O::SLshl1AddU32: {
                // Per-iteration coordinate derived only from the current
                // induction value. It cannot change the bound or survive exit.
                const auto reg = scalar(i.destination);
                if (!exit_test || step || reg == none || scratch[reg] ||
                    scalar(i.source0) != scalar(test->source0) ||
                    i.source1.kind != K::IntegerInlineConstant) return false;
                scratch.set(reg);
                break;
            }
            case O::SMovB32:
                if (post && scalar(i.destination) != none &&
                    (i.source0.kind == K::LiteralConstant || i.source0.kind == K::IntegerInlineConstant)) {
                    scratch.set(scalar(i.destination));
                    break;
                }
                if (move || scalar(i.destination) == none || scalar(i.source0) == none) return false;
                move = p;
                break;
            case O::SAddI32:
                if (step || i.family != RdnaInstructionFamily::SOP2 ||
                    i.source1.kind != K::IntegerInlineConstant || i.source1.value != 1 ||
                    scalar(i.source0) == none || scalar(i.destination) == none) return false;
                step = p;
                break;
            case O::SCmpLtI32: case O::SCmpLeI32: case O::SCmpLtU32:
                if (test || scalar(i.source0) == none) return false;
                test = p;
                break;
            case O::SCbranchScc0:
                if (post || exit_test || !test || test->programCounter+4*test->wordCount != i.programCounter ||
                    i.branchTarget != end+4 || i.wordCount != 1) return false;
                exit_test = i.programCounter;
                break;
            case O::SAndB32: case O::SCmpEqU32: case O::SCselectB64: {
                // Arm-local channel masks may be used in this iteration
                // only. They cannot determine or overwrite the exit SCC.
                if (!post || test) return false;
                if (i.op == O::SCmpEqU32) { mask_result = true; break; }
                const auto n = scalar(i.destination);
                if (n == none) return false;
                scratch.set(n);
                if (i.op == O::SCselectB64) {
                    if (!mask_result || (n & 1)) return false;
                    scratch.set(n+1);
                }
                mask_result = false;
                break;
            }
            default: return false;
            }
        }
        if (!step || !test || (!post && !exit_test) || (arm && !sampled)) return false;
        compare = test->programCounter;
        counter = scalar(step->source0);
        if (scratch[counter] || (counter & ~1u) == pred.saved) return false;
        if (zeroed && *zeroed != counter) return false;
        const auto init = zeroed ? "0u" : pred.literals[counter];
        unsigned value = 0;
        if (init.size() < 2 || init.back() != 'u') return false;
        const auto parsed = std::from_chars(init.data(),init.data()+init.size()-1,value);
        if (parsed.ec != std::errc{} || parsed.ptr != init.data()+init.size()-1 || value > 0x7fffu)
            return false;
        const auto& limit = test->source1;
        if (limit.kind == K::IntegerInlineConstant) {
            if (limit.value > 0x7fffu) return false;
        } else {
            // Unsigned c < bound with ++c only on the taken path never
            // wraps, even for UINT_MAX. Check the immutable source at exit_test.
            limit_reg = scalar(limit);
            if (post || test->op != O::SCmpLtU32 || limit_reg == none ||
                limit_reg == counter || scratch[limit_reg]) return false;
        }
        if (post) {
            if (step->programCounter >= compare || scalar(step->destination) != counter) return false;
            if (move) {
                copy = scalar(move->destination);
                if (copy == counter || scratch[copy] || move->programCounter >= step->programCounter ||
                    scalar(move->source0) != counter || scalar(test->source0) != copy) return false;
            } else if (scalar(test->source0) != counter) return false;
        } else {
            if (scalar(test->source0) != counter) return false;
            if (move) {
                copy = scalar(step->destination);
                if (copy == counter || copy == limit_reg || step->programCounter >= compare ||
                    move->programCounter <= exit_test || scalar(move->destination) != counter ||
                    scalar(move->source0) != copy) return false;
            } else if (step->programCounter <= exit_test || scalar(step->destination) != counter)
                return false;
        }
        return copy == none || (copy & ~1u) != pred.saved;
    }

    // Two unsigned half-open ranges. Only the inner body may issue
    // image reads. The outer prefix must reset its counter on every row.
    bool match_grid(const ShaderRecompiler::RdnaProgram& program, unsigned start, unsigned end,
                    const PixelPredicates& pred, PixelLoop& inner) {
        using namespace ShaderRecompiler;
        if (pred.guarded() || !pred.copies.empty() || end < start+36) return false;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        auto range = [&](PixelLoop& range, unsigned first, unsigned last) {
            const auto *test = at(first), *skip = at(first+4), *back = at(last);
            if (!test || test->op != O::SCmpLtU32 ||
                !skip || skip->op != O::SCbranchScc0 || skip->branchTarget != last+4 ||
                !back || back->op != O::SBranch || back->branchTarget != first ||
                !at(last+4)) return false;
            for (auto i : {test,skip,back})
                if (i->wordCount != 1 || !i->unsupportedReason.empty()) return false;
            range.counter = scalar(test->source0);
            range.limit_reg = scalar(test->source1);
            range.entry = first;
            range.exit_test = first+4;
            range.latch = last;
            range.prefix = "loop" + std::to_string(first);
            return range.counter != none && range.limit_reg != none;
        };
        auto increment = [](const Inst& i, unsigned reg) {
            return i.op == O::SAddI32 && i.family == RdnaInstructionFamily::SOP2 &&
                   scalar(i.destination) == reg && scalar(i.source0) == reg &&
                   i.source1.kind == K::IntegerInlineConstant && i.source1.value == 1;
        };
        const auto* step = at(end-4);
        if (!range(*this,start,end) || !step || !step->unsupportedReason.empty() ||
            step->wordCount != 1 || !increment(*step,counter)) return false;

        unsigned reset = none, initial = none;
        bool advanced = false, loaded = false, sampled = false;
        PixelLoop* scope = this;
        for (unsigned pc = start+8; pc < end-8;) {
            const auto* i = at(pc);
            if (!i || !i->wordCount || !i->unsupportedReason.empty() ||
                i->wordCount > (end-8-pc)/4) return false;
            pc += 4*i->wordCount;
            switch (i->op) {
            case O::SMovB32:
                if (scope != this || reset != none || scalar(i->destination) == none ||
                    scalar(i->source0) == none) return false;
                reset = scalar(i->destination);
                initial = scalar(i->source0);
                break;
            case O::SCmpLtU32:
                if (scope != this || !range(inner,i->programCounter,end-8) ||
                    reset != inner.counter || reset == counter) return false;
                // Both bounds and the row seed must survive either step.
                for (auto r : {initial,limit_reg,inner.limit_reg})
                    if (r == counter || r == reset) return false;
                scratch.set(reset);
                scope = &inner;
                pc += 4;
                break;
            case O::SAddI32:
                if (scope != &inner || advanced || !increment(*i,inner.counter)) return false;
                advanced = true;
                break;
            case O::SWaitcnt:
                if (scope != &inner || i->rawWords[0] != 0xbf8c3f70u) return false;
                break;
            case O::ImageLoad: case O::ImageSample: case O::ImageSampleLz:
                if (scope != &inner || i->imageDimension != RdnaImageDimension::Dim2D) return false;
                if (i->op == O::ImageLoad) loaded = true;
                else {
                    if (i->imageSampleFlags != RdnaImageSampleFlagLevelZero) return false;
                    sampled = true;
                }
                [[fallthrough]];
            case O::VCvtF32I32: case O::VCvtF32U32: case O::VMulF32: case O::VMovB32:
            case O::VMaxF32: case O::VAddF32: case O::VMacF32: {
                const unsigned count = i->family == RdnaInstructionFamily::MIMG ? i->dataDwordCount : 1;
                if (i->destination.kind != K::VectorRegister || i->source0.dpp || i->source0.dpp8 ||
                    !count || i->destination.reg+count > writes.size()) return false;
                for (unsigned n = 0; n < count; ++n) scope->writes.set(i->destination.reg+n);
                break;
            }
            default: return false;
            }
        }
        writes |= inner.writes;
        return advanced && loaded && sampled;
    }

    // A counted outer loop with a uniform VCC choice of two complete
    // post-test loops. Save the old counter before the split. The arms
    // may reuse its register, but neither may touch the saved value.
    bool match_arms(const ShaderRecompiler::RdnaProgram& program, unsigned start, unsigned end,
                    const PixelPredicates& pred) {
        using namespace ShaderRecompiler;
        if (pred.guarded() || !pred.copies.empty() || end < start+32) return false;
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto *edge = at(end), *test = at(end-4), *step = at(end-8);
        if (!edge || edge->op != O::SCbranchScc1 || edge->wordCount != 1 ||
            !edge->unsupportedReason.empty() || !at(end+4) ||
            !test || test->op != O::SCmpLtI32 || test->source1.kind != K::IntegerInlineConstant ||
            test->source1.value > 0x7fffu || !step || step->op != O::SAddI32 ||
            step->family != RdnaInstructionFamily::SOP2 || step->source1.kind != K::IntegerInlineConstant ||
            step->source1.value != 1) return false;
        counter = scalar(step->destination);
        copy = scalar(step->source0);
        if (counter >= 106 || copy >= 106 || counter == copy || scalar(test->source0) != copy ||
            pred.literals[counter] != "0u") return false;

        bool saved = false, vote = false;
        unsigned pc = start;
        for (; pc < end-8;) {
            const auto* i = at(pc);
            if (!i || !i->wordCount || !i->unsupportedReason.empty()) return false;
            if (i->op == O::SCbranchVccz) break;
            switch (i->op) {
            case O::VCvtF32I32: case O::VFmaF32: case O::VCosF32:
                if (i->destination.kind != K::VectorRegister || i->destination.reg >= writes.size() ||
                    i->source0.dpp || i->source0.dpp8) return false;
                writes.set(i->destination.reg);
                break;
            case O::SMovB32: {
                const auto dst = scalar(i->destination);
                if (dst >= 106 || dst == counter) return false;
                if (dst == copy) {
                    if (saved || scalar(i->source0) != counter) return false;
                    saved = true;
                } else {
                    if (i->source0.kind != K::LiteralConstant) return false;
                    scratch.set(dst);
                }
                break;
            }
            case O::SWaitcnt:
                if (i->rawWords[0] != 0xbf8cc07fu) return false;
                break;
            case O::VCmpNeqF32:
                if (vote || i->destination.kind != K::VccLo) return false;
                vote = true;
                scratch.set(106).set(107);
                break;
            default: return false;
            }
            pc += 4*i->wordCount;
        }
        if (!saved || !vote || pc >= end-8) return false;
        const auto alternate = at(pc)->branchTarget;
        if (alternate <= pc+12 || alternate >= end-16) return false;
        const auto* jump = at(alternate-4);
        if (!jump || jump->op != O::SBranch || jump->branchTarget != end-8) return false;
        auto arm = [&](unsigned init, unsigned back) {
            const auto *zero = at(init), *branch = at(back);
            if (!zero || zero->op != O::SMovB32 || zero->wordCount != 1 ||
                zero->source0.kind != K::IntegerInlineConstant || zero->source0.value ||
                !branch || branch->op != O::SCbranchScc1 || branch->branchTarget != init+4)
                return false;
            PixelLoop inner;
            if (!inner.match(program,init+4,back,pred,scalar(zero->destination)) ||
                inner.counter == copy || inner.copy == copy || inner.scratch[copy]) return false;
            scratch |= inner.scratch;
            scratch.set(inner.counter);
            if (inner.copy != none) scratch.set(inner.copy);
            writes |= inner.writes;
            return true;
        };
        // Each counter starts at zero. Even a comparison against the
        // saved value with an inclusive short limit exits before 32770.
        if (!arm(pc+4,alternate-8) || !arm(alternate,end-12)) return false;
        post = true;
        entry = start;
        latch = end;
        prefix = "loop" + std::to_string(start);
        return true;
    }

    std::string carried(unsigned reg) const { return prefix + "v" + std::to_string(reg); }
    void begin(PixelPredicates& pred, PixelInputs& inputs, ScalarMemory& sm, std::string& body, auto require) {
        const auto init = pred.literals[counter].empty() ? sm.read(counter) : pred.literals[counter];
        body += "    uint " + prefix + " = " + init + ";\n";
        for (unsigned r = 0; r < scratch.size(); ++r) {
            if (r != counter && r != copy && !scratch[r]) continue;
            pred.overwrite(r,require);
            sm.invalidate(r);
        }
        pred.literals[counter] = prefix;
        for (unsigned r = 0; r < writes.size(); ++r) if (writes[r]) {
            require(!inputs.packed[r] || inputs.packed[r] == packed_zero);
            inputs.packed[r] = 0;
            auto& x = inputs.regs[r];
            const auto name = carried(r);
            body += "    uint " + name + (x.empty() ? "" : " = " + x) + ";\n";
            if (!x.empty()) x = name;
            else pred.conditional.set(r); // cannot read an uninitialized carried value
        }
        body += "    for (;;) {\n";
    }

    void transfer(const PixelInputs& inputs, std::string& body, bool exiting, auto require) {
        for (unsigned r = 0; r < writes.size(); ++r) if (writes[r]) {
            require(!inputs.pending[r] && !inputs.partial[r] &&
                    (!inputs.packed[r] || inputs.packed[r] == packed_zero));
            const auto& x = inputs.regs[r];
            if (exiting && !x.empty()) defined.set(r);
            if (!x.empty() && x != carried(r)) body += "        " + carried(r) + " = " + x + ";\n";
        }
    }

    void branch(unsigned pc, PixelPredicates& pred, PixelInputs& inputs, ScalarMemory& sm,
                std::string& body, auto require) {
        require(inputs.issued == inputs.retired);
        if (pc == exit_test) {
            require(!pred.scc.empty());
            if (limit_reg != none) {
                const auto limit = sm.value(limit_reg);
                const auto& terms = limit.terms;
                const bool shifted = terms.size() == 3 && terms[1].op == ScalarOffset::literal &&
                                     terms[1].value < 32 && terms[2].op == ScalarOffset::shr;
                require((terms.size() == 1 || shifted) && terms[0].op == ScalarOffset::loaded);
            }
            body += "        if (!(" + pred.scc + ")) {\n";
            transfer(inputs,body,true,require);
            body += "            break;\n        }\n";
            return;
        }
        require(pc == latch && !pred.literals[counter].empty());
        transfer(inputs,body,post,require);
        body += "        " + prefix + " = " + pred.literals[counter] + ";\n";
        if (post) {
            require(!pred.scc.empty());
            body += "        if (!(" + pred.scc + ")) break;\n";
        }
        body += "    }\n";
        for (unsigned r = 0; r < writes.size(); ++r) if (writes[r]) {
            inputs.packed[r] = 0;
            inputs.regs[r] = defined[r] ? carried(r) : "";
            pred.conditional.set(r,!defined[r]);
        }
        for (unsigned r = 0; r < scratch.size(); ++r) if (r == counter || r == copy || scratch[r]) {
            pred.overwrite(r,require);
            sm.invalidate(r);
        }
        pred.literals[counter] = prefix;
        if (copy != none) pred.literals[copy] = "(" + prefix + (post ? " - 1u)" : " + 1u)");
        pred.scc = "false";
    }
};
}
