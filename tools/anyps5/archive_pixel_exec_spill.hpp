#pragma once

#include "RdnaDecoder/RdnaProgram.hpp"

namespace archive_graphics {
// EXEC bits are opaque. Track one WQM snapshot in two distinct lanes,
// never as scalar expressions or as a whole VGPR. The ordinary lane
// checks at both ends rule out pending and intervening full VGPR writes.
struct PixelExecSpill {
    static constexpr unsigned none = ~0u;
    unsigned high = none, low = none, restoring = none;

    bool contains(unsigned key) const { return key == high || key == low; }

    void store(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, unsigned key,
               unsigned src, unsigned saved, auto require) {
        using namespace ShaderRecompiler;
        if (src == saved+1) {
            // Accept only a complete high-then-low spill. Interpolation
            // cannot change the saved scalar pair.
            auto next = FindInstructionAtProgramCounter(program,i.programCounter + 4*i.wordCount);
            while (next && next->family == RdnaInstructionFamily::VINTRP)
                next = FindInstructionAtProgramCounter(program,next->programCounter + 4*next->wordCount);
            require(high == none && next && next->op == RdnaOpcode::VWritelaneB32 &&
                    next->source0.kind == RdnaOperandKind::ScalarRegister && next->source0.reg == saved);
            high = key;
        } else {
            require(src == saved && high != none && low == none);
            low = key;
        }
    }

    // While the high word is live, allow pure vector work and unrelated
    // scalar lane reloads. A scalar pair write could clobber either half.
    void check(const ShaderRecompiler::RdnaInstruction& i, auto require) const {
        using namespace ShaderRecompiler;
        if (restoring != none)
            require((i.op == RdnaOpcode::VReadlaneB32 && i.destination.reg != restoring) ||
                    i.destination.kind == RdnaOperandKind::VectorRegister);
    }

    void reload(unsigned key, unsigned dst, unsigned& saved, auto require) {
        if (key == high) {
            require(restoring == none && dst <= 101 && (dst & 1u));
            restoring = dst;
        } else {
            require(key == low && restoring == dst+1);
            saved = dst;
            restoring = none;
        }
    }
};
}
