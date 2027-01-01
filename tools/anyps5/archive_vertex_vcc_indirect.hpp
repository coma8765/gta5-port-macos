#pragma once
#include "archive_vertex_vcc_read.hpp"

namespace archive_graphics {
// An implicit VCC comparison can also read through a loaded descriptor.
// Choose the reload layout only for that provenance. VertexVccRead still
// checks the exact parent, byte ranges, drains and conditional offset.
inline VertexVccRead vertex_vcc_alternate(const ShaderRecompiler::RdnaProgram& program,
                                          unsigned target, int test, std::span<const Read> reads) {
    if (test & vertex_direct_vcc) {
        const int index = test & ~vertex_direct_vcc;
        const auto* first = ShaderRecompiler::FindInstructionAtProgramCounter(program,target);
        if (first && first->op == ShaderRecompiler::RdnaOpcode::SLoadDwordx4 &&
            unsigned(index) < reads.size() && reads[index].parent >= 0)
            return {target,index};
    }
    return {target,test};
}
}
