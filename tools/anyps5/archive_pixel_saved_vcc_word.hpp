#pragma once

#include "archive_pixel_predicates.hpp"

namespace archive_graphics {
// SCSELECT saves EXEC or zero from an unsigned comparison. The next
// copy replaces VCC, so retain the retired DWORD for draw-time binding.
struct PixelSavedVccWord {
    using Inst = ShaderRecompiler::RdnaInstruction;
    using K = ShaderRecompiler::RdnaOperandKind;
    using O = ShaderRecompiler::RdnaOpcode;
    static constexpr auto op = ScalarCompare::direct_u32_gt_zero;
    unsigned branch, pair, load;

    static bool vector(const Inst& i) {
        if (i.destination.kind != K::VectorRegister) return false;
        switch (i.op) {
        case O::VAddF32: case O::VSubF32: case O::VMulF32: case O::VMacF32:
        case O::VMadF32: case O::VMadakF32: case O::VMadmkF32: case O::VMaxF32:
        case O::VRcpF32: case O::VRsqF32: case O::VExpF32: case O::VCndmaskB32:
            return true;
        default: return false;
        }
    }

    static bool literal(const Inst& i) {
        return i.op == O::SMovB32 && i.wordCount == 2 && i.source0.kind == K::LiteralConstant &&
               (i.destination.kind == K::ScalarRegister || i.destination.kind == K::VccHi);
    }

    // One same-descriptor word and its own drain. Do not use a skipped
    // wait to retire earlier work, or infer coverage from a lower offset.
    static bool arm(std::span<const Inst> code, unsigned target, unsigned base) {
        bool issued = false, drained = false, used = false;
        for (const auto& i : code) {
            if (i.programCounter >= target) return i.programCounter == target && used;
            if (!i.unsupportedReason.empty()) return false;
            if (i.op == O::SBufferLoadDword) {
                if (issued || i.wordCount != 2 || i.rawWords[0] != (0xf4201a80u | (base>>1)) ||
                    (i.rawWords[1] & 0xfff00003u) != 0xfa000000u) return false;
                issued = true;
            } else if (i.op == O::SWaitcnt) {
                if (!issued || drained || i.rawWords[0] != 0xbf8cc07fu) return false;
                drained = true;
            } else if (literal(i)) {
                if (i.destination.kind == K::ScalarRegister && i.destination.reg >= base &&
                    i.destination.reg < base+4) return false;
            } else {
                if (!vector(i)) return false;
                for (auto src : {i.source0,i.source1,i.source2})
                    if (src.kind == K::VccLo) {
                        if (!drained || used || i.op != O::VMulF32 || i.source0.kind != K::VccLo)
                            return false;
                        used = true;
                    }
            }
        }
        return false;
    }

    static std::optional<PixelSavedVccWord> match(std::span<const Inst> code,
            const ScalarMemory& sm, std::span<const Read> reads) {
        if (code.empty()) return {};
        const auto& cmp = code.front();
        if (cmp.op != O::SCmpLgU32 || cmp.wordCount != 1 || cmp.rawWords[0] != 0xbf076a80u)
            return {};
        const auto index = sm.retired_count_load(106);
        if (!index || *index >= reads.size() ||
            !predicate_source(reads[*index],reads.first(*index),op,0)) return {};
        const unsigned base = reads[*index].sgpr;
        if (!sm.direct(base,4)) return {};

        // Preserve SCC until SCSELECT, then both saved words and VCC.
        // Vector instructions in this interval cannot change EXEC or SCC.
        unsigned n = 1;
        while (n < code.size() && vector(code[n])) ++n;
        if (n+1 >= code.size()) return {};
        const auto& select = code[n];
        const unsigned pair = select.destination.reg;
        if (select.op != O::SCselectB64 || select.destination.kind != K::ScalarRegister ||
            !PixelPredicates::pair(select.destination) || select.wordCount != 1 ||
            (pair < base+4 && pair+2 > base) ||
            select.rawWords[0] != (0x8580807eu | pair<<16) ||
            code[n+1].op != O::SMovB64 || code[n+1].wordCount != 1 ||
            code[n+1].rawWords[0] != (0xbeea0400u | pair)) return {};
        for (n += 2; n < code.size(); ++n) {
            const auto& i = code[n];
            if (vector(i)) continue;
            if (literal(i) && i.destination.kind == K::ScalarRegister &&
                (i.destination.reg & ~1u) != pair &&
                (i.destination.reg < base || i.destination.reg >= base+4)) continue;
            if (i.op != O::SCbranchVccnz || i.wordCount != 1 ||
                (i.rawWords[0] & 0xffff8000u) != 0xbf870000u ||
                i.branchTarget != i.programCounter+4+4*(i.rawWords[0]&0xffffu) ||
                !arm(code.subspan(n+1),i.branchTarget,base)) return {};
            return PixelSavedVccWord{i.programCounter,pair,*index};
        }
        return {};
    }

    bool skip(std::span<Read> reads, const PixelRequest& request) const {
        const auto prior = reads.first(load+1);
        const auto bound = archive_graphics::bind(prior,request.users,request.memory);
        const ScalarOffset word{{{ScalarOffset::loaded,load,0}}};
        const bool nonzero = resolve_word(word,prior,bound,request.users) != 0;
        reads[load].predicate = ScalarPredicate{op,0,nonzero};
        return nonzero;
    }
};
}
