#pragma once
#include "gpu/commands.hpp"
#include <cstring>

namespace ps5::gpu {
// Pinned AnyPS5 RdnaScalarOpDecoder and RdnaVectorOpDecoder. This is an
// effects check, not a shader translation: straight-line ALU, allocation,
// primitive/position exports, then termination. No memory, branch, indirect
// execution, trap, or arbitrary send-message instructions.
inline void require_depth_exports(std::span<const uint8_t> code, size_t offset) {
    size_t pc = 0;
    auto reject = [&] { throw Error{"unsupported_depth_program",offset}; };
    auto next = [&] {
        if (pc >= 256 || pc >= code.size()/4) reject();
        Word w;
        std::memcpy(&w,code.data()+4*pc++,4);
        return w;
    };
    auto source = [&](Word sel) {
        // No SDWA, DPP, literal or other extended source encodings.
        if (sel >= 249 && sel < 256) reject();
    };
    bool allocation = false, primitive = false, position = false;
    for (;;) {
        Word w = next();
        if (w == 0xbf810000) {
            if (!(allocation && primitive && position)) reject();
            return;
        }
        if (position) reject();
        if (w == 0xbf800000 || (w & 0xfffffff0) == 0xbfa00000 ||
            (w & 0xffff0000) == 0xbf8c0000) continue;
        if (w == 0xbf900009 && !allocation) { allocation = true; continue; }
        if (w == 0xf8000941 && allocation && !primitive) {
            if (next()) reject();
            primitive = true;
            continue;
        }
        if (w == 0xf80008cf && primitive) {
            next();
            position = true;
            continue;
        }
        switch (w & 0xff800000) {
        case 0x93800000: case 0x8f000000: case 0x87000000: // BFE, SHL, AND
        case 0x88000000: case 0x81800000: case 0x90800000: // OR, SUB, SHR64
            if ((w & 255) == 255 || ((w >> 8) & 255) == 255) next();
            continue;
        }
        if (w >> 25 == 0x1b || w >> 25 == 0x16 ||
            (w >> 25 == 0x3f && (((w >> 9) & 255) == 1 || ((w >> 9) & 255) == 6))) {
            source(w & 511);
            continue;
        }
        if (w >> 16 == 0xd541) {
            const auto operands = next();
            for (auto shift : {0,9,18}) source((operands >> shift) & 511);
            continue;
        }
        reject();
    }
}
}
