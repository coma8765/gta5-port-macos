#pragma once

#include "archive_exec_compare.hpp"
#include "archive_pixel_guarded_read.hpp"

namespace archive_graphics {
// Two EXECZ edges share the outer save. The inner compare has no second
// destination on RDNA. It narrows EXEC without replacing VCC or saving a
// new mask. First select the inner writes, then the outer writes.
struct PixelCmpxLtRestore {
    unsigned load{}, drain{};

    void enter(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, const PixelRequest& request,
               PixelPredicates& pred, const PixelInputs& inputs, auto read, auto define, auto require) {
        using namespace ShaderRecompiler;
        using O = RdnaOpcode;
        using K = RdnaOperandKind;
        require(!load && pred.regions.size() == 1 && pred.copies.empty() && !pred.expanding &&
                pred.saved != pred.none && i.wordCount == 1 && i.opcodeId == 0x11 &&
                i.destination2.kind == K::Unknown && i.source0.kind == K::IntegerInlineConstant &&
                i.source0.value == 0 && i.source1.kind == K::VectorRegister &&
                i.rawWords[0] == (0x7c220080u | (i.source1.reg << 9)) &&
                !inputs.regs.at(i.source1.reg).empty());
        const auto& outer = pred.regions.front();
        auto at = [&](unsigned pc) -> const RdnaInstruction& {
            const auto* op = FindInstructionAtProgramCounter(program,pc);
            require(op && op->wordCount && op->unsupportedReason.empty());
            return *op;
        };
        require(!outer.alternate && outer.restore != pred.none && outer.restore != pred.saved &&
                !outer.restore_pc && !outer.outer_restore && !outer.filter_restore &&
                at(outer.start).op == O::SAndSaveexecB64 &&
                at(outer.start+4).op == O::SCbranchExecz &&
                at(outer.start+4).branchTarget == outer.target &&
                comparison_arm(program,i,outer.restore,require) == outer.target);

        // Only lane arithmetic and one already covered word are allowed.
        // No helper expansion, new sample, scalar vote or escaping VCC use.
        for (unsigned pc = i.programCounter+8; pc < outer.target;) {
            const auto& op = at(pc);
            if (op.op == O::SBufferLoadDword) {
                require(!load && PixelReadChoice::direct(&op) && op.destination.kind == K::VccLo);
                load = pc;
            } else if (op.op == O::SWaitcnt) {
                require(load && !drain && op.rawWords[0] == 0xbf8cc07fu);
                drain = pc;
            } else if (drain) {
                require(op.op == O::VMacF32 && op.source0.kind == K::VccLo &&
                        op.destination.kind == K::VectorRegister);
            } else {
                require(op.destination.kind == K::VectorRegister &&
                        (op.op == O::VMulF32 || op.op == O::VRcpF32 ||
                         op.op == O::VMacF32 || op.op == O::VMadF32));
            }
            pc += 4*op.wordCount;
        }
        require(drain && drain+4 < outer.target);
        unsigned pc = outer.target+4;
        for (unsigned n = 0; n < 2; ++n) {
            const auto& pack = at(pc);
            require(pack.op == O::VCvtPkrtzF16F32 && pack.source0.kind == K::VectorRegister &&
                    pack.source1.kind == K::VectorRegister);
            pc += 4*pack.wordCount;
        }
        require(at(pc).rawWords[0] == (0xbefe0400u | pred.saved) && at(pc+4).op == O::Exp &&
                at(pc+12).op == O::SEndpgm);

        // Ordered +0 < x. Raw analysis compares the supplied bits. A linked
        // draw must specify its FP32 input denormal mode.
        require(!request.linked || request.float_mode.has_value());
        auto test = exec_comparison(i,read,pred.compare_float,require);
        if (request.float_mode && !(*request.float_mode & 0x10u))
            test = "((" + read(i.source1) + " & 0x7fffffffu) >= 0x00800000u) && " + test;
        const auto bit = define("bool","(" + outer.condition + ") && (" + test + ")");
        pred.enter(bit,i.programCounter,outer.target,pred.none,inputs,require);
    }
};
}
