#pragma once
#include "archive_alu.hpp"

namespace archive_graphics {
// The branch skips only to the exact restore. Each invocation can then
// select its own write without reconstructing a wave32 or wave64 ballot.
inline unsigned comparison_arm(const ShaderRecompiler::RdnaProgram& program,
                               const ShaderRecompiler::RdnaInstruction& i, unsigned pair, auto require) {
    using namespace ShaderRecompiler;
    using K = RdnaOperandKind;
    using O = RdnaOpcode;
    require(i.family == RdnaInstructionFamily::VOPC && i.destination.kind == K::ExecLo);
    const auto src = i.rawWords[0] & 511u;
    if (src == 249) {
        require(i.wordCount == 2);
        const auto flags = i.rawWords[1] & 0xffffff00u;
        if (i.op == O::VCmpxLtU32)
            require(flags == 0x86860000u && i.source0.kind == K::ScalarRegister &&
                    i.source1.kind == K::IntegerInlineConstant);
        else require((flags & 0x7fffffffu) == 0x06060000u);
    } else require(i.wordCount == 1 && (src < 249 || src >= 256));
    const auto next = i.programCounter + 4*i.wordCount;
    const auto* branch = FindInstructionAtProgramCounter(program,next);
    require(branch && branch->op == O::SCbranchExecz && branch->wordCount == 1 &&
            branch->unsupportedReason.empty() && branch->branchTarget > next+4);
    const auto* restore = FindInstructionAtProgramCounter(program,branch->branchTarget);
    require(restore && restore->op == O::SMovB64 && restore->wordCount == 1 &&
            restore->unsupportedReason.empty() && restore->rawWords[0] == (0xbefe0400u | pair));
    return branch->branchTarget;
}

inline std::string exec_comparison(const ShaderRecompiler::RdnaInstruction& i, auto read,
                                   bool& compare_float, auto require) {
    using K = ShaderRecompiler::RdnaOperandKind;
    using O = ShaderRecompiler::RdnaOpcode;
    const auto a = i.source0.kind, b = i.source1.kind;
    const bool vector = b == K::VectorRegister;
    const bool immediate = a == K::IntegerInlineConstant && vector;
    auto relation = [&](O op) { return Compare::integer(op,read(i.source0),read(i.source1)); };
    switch (i.op) {
    case O::VCmpxLtI32:
        require(a == K::VccHi && vector && i.wordCount == 1);
        return relation(O::VCmpLtI32);
    case O::VCmpxLtU32:
        require(a == K::ScalarRegister && (vector || b == K::IntegerInlineConstant));
        return relation(O::VCmpLtU32);
    case O::VCmpxGeU32: case O::VCmpxNeU32:
        require(immediate && i.wordCount == 1);
        return relation(i.op == O::VCmpxGeU32 ? O::VCmpGeU32 : O::VCmpNeU32);
    case O::VCmpxEqU32:
        require(vector && i.wordCount == 1 && (immediate || a == K::ScalarRegister));
        return relation(O::VCmpEqU32);
    case O::VCmpxLeF32: case O::VCmpxNeqF32:
        require(immediate && i.wordCount == 1);
        break;
    case O::VCmpxNgtF32:
        require(a == K::VectorRegister && b == K::IntegerInlineConstant && i.wordCount == 2);
        break;
    default:
        require(i.op == O::VCmpxLtF32 || i.op == O::VCmpxGtF32 ||
                i.op == O::VCmpxNleF32 || i.op == O::VCmpxNltF32);
    }
    compare_float = true;
    return "rdna_compare(" + read(i.source0) + ", " + read(i.source1) + ", " +
           std::to_string(i.opcodeId & 15u) + "u)";
}
}
