#pragma once

#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// An exact copy of unfiltered whole-quad EXEC. Neither word is scalar
// data, and restoring the pair must leave the outer coverage save intact.
struct PixelWqmSpill {
    using O = ShaderRecompiler::RdnaOpcode;
    using K = ShaderRecompiler::RdnaOperandKind;
    using Instruction = ShaderRecompiler::RdnaInstruction;
    static constexpr unsigned none = ~0u;
    unsigned high = none, low = none, pair = none;
    bool complete = false;

    bool live() const { return high != none; }
    bool contains(unsigned key) const { return key == high || key == low; }

    void store(const Instruction& i, unsigned key, auto require) {
        require(i.wordCount == 2 && i.rawWords[0] == (0xd7610000u | key/64) &&
                i.rawWords[1] == (0x10000u | ((key%64) << 9) | (live() ? 126u : 127u)));
        if (!live()) {
            require(i.source0.kind == K::ExecHi);
            high = key;
        } else {
            require(low == none && i.source0.kind == K::ExecLo && key/64 == high/64 && key != high);
            low = key;
        }
    }

    void reload(const Instruction& i, unsigned key, PixelPredicates& pred, auto require) {
        const auto dst = i.destination.reg;
        require(i.destination.kind == K::ScalarRegister && dst < 102);
        require(i.wordCount == 2 && i.rawWords[0] == (0xd7600000u | dst) &&
                i.rawWords[1] == (0x10100u | ((key%64) << 9) | key/64));
        if (pair == none) {
            require(key == low && !(dst & 1u));
            pair = dst;
        } else {
            require(!complete && key == high && dst == pair+1);
            // Both words passed the ordinary scalar overwrite checks.
            // Protect them until the exact local EXEC restore.
            pred.copies.push_back({pair,0});
            complete = true;
        }
    }

    // The lane handlers check the keys and pending writes. Keep the two
    // stores adjacent and the two reloads adjacent. Permit only operations
    // with known effects while the snapshot is live.
    void check(const Instruction& i, const PixelPredicates& pred, auto require) {
        if (!live()) return;
        if (low == none) {
            require(i.op == O::VWritelaneB32 && i.source0.kind == K::ExecLo);
            return;
        }
        if (pair != none && !complete) {
            require(i.op == O::VReadlaneB32 && i.source0.kind == K::VectorRegister &&
                    i.source1.kind == K::IntegerInlineConstant &&
                    i.source0.reg == high/64 && i.source1.value == high%64);
            return;
        }
        switch (i.op) {
        case O::SMovB64:
            // The normal local-copy handler verifies the exact encoding,
            // source pair and any EXECZ target before popping the copy.
            require(i.destination.kind == K::ExecLo && pred.local_copy());
            if (complete) {
                require(pred.copies.back().pair == pair);
                *this = {};
            }
            return;
        case O::SCbranchExecz:
            // Only the existing proven nonempty fallthrough is compatible.
            require(!complete && pred.local_copy());
            return;
        case O::VReadlaneB32: case O::VWritelaneB32:
        case O::SNop: case O::SWaitcnt: case O::SMovB32:
        case O::SCmpLtI32: case O::SCselectB64:
            return;
        case O::VMovB32: case O::VMulF32: case O::VMadF32:
        case O::VMacF32: case O::VAddF32: case O::VRsqF32:
            require(i.destination.kind == K::VectorRegister && i.destination.reg != high/64);
            return;
        default:
            require(i.family == ShaderRecompiler::RdnaInstructionFamily::SMEM &&
                    i.destination.kind == K::ScalarRegister);
        }
    }
};
}
