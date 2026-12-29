#pragma once

#include "gpu/commands.hpp"
#include <array>
#include <optional>

namespace ps5::gpu {
// Four scalar definition PCs followed by the MIMG use, in words relative
// to the verified entry. The compiler checks control flow and register
// liveness. Replay re-evaluates the literal definitions from captured code.
using IndexedSamplerSites = std::array<Word,5>;
struct IndexedLiteralSampler {
    Word image_slot;
    std::array<Word,4> descriptor;
};

inline std::optional<IndexedLiteralSampler> indexed_literal_sampler(
        std::span<const Word> code, const IndexedSamplerSites& sites) {
    const auto use=sites[4];
    if (use>=code.size() || code.size()-use<2) return {};
    const auto op=code[use], regs=code[use+1];
    // GFX10 image_sample_lz, 2D array, full descriptor and no NSA.
    if (op>>26!=0x3c || ((op>>18)&127)!=0x27 || ((op>>3)&7)!=5 ||
        (op&0x8007) || (regs&0x3c000000)) return {};
    const Word image=((regs>>16)&31)*4, sampler=((regs>>21)&31)*4;
    if (image>24 || sampler>100 || (image<sampler+4 && sampler<image+8)) return {};
    IndexedLiteralSampler out{image,{}};
    for (Word i=0;i<4;++i) {
        const auto pc=sites[i];
        if (pc>=use || use-pc>64) return {};
        const auto w=code[pc];
        if (((w>>16)&127)!=sampler+i) return {};
        auto& v=out.descriptor[i];
        if ((w&0xff800000)==0xb0000000) { // S_MOVK_I32
            v=Word(int32_t(int16_t(w)));
        } else if ((w&0xff80ff00)==0xbe800300) { // S_MOV_B32
            const auto src=w&255;
            if (src>=128 && src<=192) v=src-128;
            else if (src==255 && pc+1<use) v=code[pc+1];
            else return {};
        } else if ((w&0xff800000)==0x92000000) { // S_BFM_B32
            const auto width=w&255, shift=(w>>8)&255;
            if (width<129 || width>159 || shift<128 || shift>159 ||
                width-128+shift-128>32) return {};
            v=((1u<<(width-128))-1)<<(shift-128);
        } else return {};
    }
    return out;
}
}
