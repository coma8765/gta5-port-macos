#pragma once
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

    bool match(const ShaderRecompiler::RdnaProgram& program, unsigned start, unsigned end,
               const PixelPredicates& pred) {
        using namespace ShaderRecompiler;
        const auto* edge = FindInstructionAtProgramCounter(program,end);
        if (!edge || !edge->unsupportedReason.empty() || edge->wordCount != 1 ||
            !FindInstructionAtProgramCounter(program,end+4)) return false;
        post = edge->op == O::SCbranchScc1;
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
            case O::VMovB32: case O::VMulF32: case O::VAddF32: case O::VMadF32:
            case O::VMacF32: case O::VFmaF32: case O::VExpF32: case O::VSqrtF32:
            case O::VCvtF32I32: case O::VCvtF32U32: case O::VLshrrevB32: case O::VAddNcU32:
            case O::VCndmaskB32: case O::ImageLoad:
            case O::ImageSample: case O::ImageSampleLz: {
                if (i.destination.kind != K::VectorRegister || i.source0.dpp || i.source0.dpp8)
                    return false;
                if (i.op == O::ImageLoad && !post) return false;
                const bool sample = i.op == O::ImageSample || i.op == O::ImageSampleLz;
                if (sample && (post || !exit_test)) return false;
                const unsigned count = i.op == O::ImageLoad || sample ? i.dataDwordCount : 1u;
                if (!count || i.destination.reg+count > writes.size()) return false;
                for (unsigned n = 0; n < count; ++n) writes.set(i.destination.reg+n);
                break;
            }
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
        if (!step || !test || (!post && !exit_test)) return false;
        compare = test->programCounter;
        counter = scalar(step->source0);
        if (scratch[counter] || (counter & ~1u) == pred.saved) return false;
        const auto& init = pred.literals[counter];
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

    std::string carried(unsigned reg) const { return prefix + "v" + std::to_string(reg); }
    void begin(PixelPredicates& pred, PixelInputs& inputs, ScalarMemory& sm, std::string& body, auto require) {
        body += "    uint " + prefix + " = " + pred.literals[counter] + ";\n";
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
        require(!pred.guarded() && inputs.issued == inputs.retired);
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
