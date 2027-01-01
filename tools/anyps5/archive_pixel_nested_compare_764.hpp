#pragma once
#include "archive_exec_compare.hpp"
#include "archive_pixel_exec_quad_632.hpp"

namespace archive_graphics {
// A saved VCC pair restores the enclosing EXEC after either EXECZ.
// The compare reads a new literal, not the last word of the retired quad.
inline void pixel_nested_compare_764(const ShaderRecompiler::RdnaProgram& program,
        const ShaderRecompiler::RdnaInstruction& i, const PixelExecQuad632& quad,
        const PixelRequest& request, PixelPredicates& pred, const PixelInputs& inputs,
        auto read, auto define, auto require) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    using O = RdnaOpcode;
    require(pred.regions.size() == 2 && !pred.expanding && pred.copies.empty());
    const auto& outer = pred.regions.front();
    const auto& inner = pred.regions.back();
    const unsigned pc = i.programCounter;
    require(quad.owner == outer.target+4 && quad.drain >= 16 && quad.drain < inner.start &&
            !outer.alternate && !inner.alternate && !inner.outer_restore && !inner.restore_pc &&
            inner.restore == 106 && inner.target < outer.target && pc >= inner.start+24 &&
            i.wordCount == 1 && i.opcodeId == 0x11 && i.destination2.kind == K::Unknown &&
            i.source0.kind == K::ScalarRegister && i.source1.kind == K::VectorRegister &&
            i.rawWords[0] == (0x7c220000u | (i.source1.reg << 9) | i.source0.reg) &&
            !inputs.regs.at(i.source1.reg).empty());
    auto at = [&](unsigned p) -> const RdnaInstruction& {
        const auto* op = FindInstructionAtProgramCounter(program,p);
        require(op && op->wordCount && op->unsupportedReason.empty());
        return *op;
    };
    const auto& load = at(quad.drain-16);
    const auto& save = at(inner.start);
    const auto& edge = at(inner.start+4);
    require(load.op == O::SBufferLoadDwordx4 && load.destination.reg+3 == i.source0.reg &&
            save.op == O::SAndSaveexecB64 && save.wordCount == 1 && save.destination.kind == K::VccLo &&
            save.source0.kind == K::ScalarRegister && edge.op == O::SCbranchExecz &&
            edge.wordCount == 1 && edge.branchTarget == inner.target && comparison_arm(program,i,106,require) == inner.target);

    // Exclude further votes, scalar effects, pending work and any other
    // exits. Normal vector lowering checks each operand and modifier.
    const RdnaInstruction* literal = nullptr;
    for (unsigned p = inner.start+8; p < inner.target;) {
        if (p == pc) { p += 8; continue; }
        const auto& op = at(p);
        if (op.op == O::SMovB32) {
            require(!literal && p < pc && op.wordCount == 2 &&
                    op.rawWords[0] == (0xbe8003ffu | i.source0.reg << 16) &&
                    op.source0.kind == K::LiteralConstant);
            literal = &op;
        } else {
            require(op.destination.kind == K::VectorRegister &&
                    (op.op == O::VMovB32 || op.op == O::VMulF32 || op.op == O::VExpF32 ||
                     op.op == O::VAddF32 || op.op == O::VMaxF32 || op.op == O::VMacF32 ||
                     op.op == O::VMadF32 || op.op == O::VRsqF32));
        }
        p += 4*op.wordCount;
    }
    require(literal && read(i.source0) == std::to_string(literal->rawWords[1]) + "u" &&
            (!request.linked || request.float_mode.has_value()));
    // Apply the linked FP32 input mode to both operands. Ordered LT
    // treats either sign of flushed zero identically.
    auto operand = [&](const RdnaOperand& arg) {
        const auto x = read(arg);
        if (request.float_mode && !(*request.float_mode & 0x10u))
            return "((" + x + " & 0x7fffffffu) < 0x00800000u ? 0u : " + x + ")";
        return x;
    };
    const auto test = exec_comparison(i,operand,pred.compare_float,require);
    const auto bit = define("bool","(" + pred.active_lanes() + ") && (" + test + ")");
    pred.enter(bit,pc,inner.target,pred.none,inputs,require);
}
}
