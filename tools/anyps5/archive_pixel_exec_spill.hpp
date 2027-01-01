#pragma once

#include "archive_pixel_exports.hpp"
#include "archive_program.hpp"
#include <algorithm>

namespace archive_graphics {
// Registration is resolved after resources() on reduced draws. Check the
// active entry and decoded bytes once per translation. Fixture inspection
// has explicit control registers but no submission or registered allocation.
inline unsigned pixel_lane_width(const PixelRequest& request,
                                 const ShaderRecompiler::RdnaProgram& program) {
    if (!request.verified_draw || !request.wave_size) return request.wave_size;
    if (!request.base || request.base != request.wave_entry) return 0;
    try {
        program_pc(request.base,program,0,request.memory,"pixel");
    } catch (const std::runtime_error&) {
        return 0; // width-independent operations remain available
    }
    // program.code borrows storage. After an in-place rebind it can match
    // the new snapshot while the decoded instructions still describe the
    // old EXEC writes. Check the decoder's saved words at their own PCs.
    for (const auto& i : program.instructions) {
        const auto offset = i.programCounter / 4;
        if (i.programCounter % 4 || !i.wordCount || i.wordCount > i.rawWords.size() ||
            offset > program.code.size() || i.wordCount > program.code.size() - offset ||
            !std::equal(i.rawWords.begin(),i.rawWords.begin()+i.wordCount,program.code.begin()+offset))
            return 0;
    }
    return request.wave_size;
}

// EXEC bits are opaque. Track one WQM snapshot in two distinct lanes,
// never as scalar expressions or as a whole VGPR. The ordinary lane
// checks at both ends rule out pending and intervening full VGPR writes.
struct PixelExecSpill {
    static constexpr unsigned none = ~0u;
    unsigned high = none, low = none, restoring = none;

    // The outer mask stays in the spill lanes. A single intervening
    // snapshot of live WQM EXEC belongs to the predicate copy stack.
    unsigned copy = none;

    bool between_stores() const { return high != none && low == none; }

    bool contains(unsigned key) const { return key == high || key == low; }

    void store(const ShaderRecompiler::RdnaProgram& program,
               const ShaderRecompiler::RdnaInstruction& i, unsigned key,
               unsigned src, unsigned saved, auto require) {
        using namespace ShaderRecompiler;
        if (src == saved+1) {
            // A separated pair is safe only on one straight-line path.
            // The translator still validates every intervening instruction.
            auto next = FindInstructionAtProgramCounter(program,i.programCounter + 4*i.wordCount);
            using F = RdnaInstructionFamily;
            using K = RdnaOperandKind;
            using O = RdnaOpcode;
            for (; next && next->op != O::VWritelaneB32;
                 next = FindInstructionAtProgramCounter(program,next->programCounter + 4*next->wordCount)) {
                const auto& d = next->destination;
                if (next->family == F::VINTRP) {
                    require(d.kind == K::VectorRegister && d.reg != i.destination.reg);
                } else if (next->op == O::SWqmB64 || next->op == O::SWaitcnt || next->op == O::SNop) {
                    continue;
                } else if (next->op == O::SMovB64) {
                    require(copy == none && d.kind == K::ScalarRegister && d.reg <= 100 &&
                            !(d.reg & 1u) && d.reg != saved && next->source0.kind == K::ExecLo &&
                            next->rawWords[0] == (0xbe80047eu | (d.reg << 16)));
                    copy = d.reg;
                } else if (next->op == O::SMovB32 && d.kind == K::M0) {
                    continue;
                } else {
                    const bool load = next->family == F::SMEM;
                    require(load || next->op == O::SBfmB32 || next->op == O::SMovB32 || next->op == O::SMovkI32);
                    const auto words = load ? next->dataDwordCount : 1u;
                    require(words && d.kind == K::ScalarRegister && (d.reg+words <= saved || d.reg >= saved+2) &&
                            (copy == none || d.reg+words <= copy || d.reg >= copy+2));
                }
            }
            require(high == none && next && next->source0.kind == K::ScalarRegister &&
                    next->source0.reg == saved && next->destination.reg == i.destination.reg &&
                    next->source1.kind == K::IntegerInlineConstant && next->source1.value != i.source1.value);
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
