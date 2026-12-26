#pragma once

#include "gpu/commands.hpp"
#include <bit>
#include <bitset>
#include <span>

namespace ps5::gpu {
namespace sampler_detail {
inline std::optional<Word> integer(Word src) {
    if (src >= 128 && src <= 192) return src - 128;
    if (src >= 193 && src <= 208) return 192u - src;
    return {};
}

// Only instructions with no general SGPR destination. These opcodes have
// no mandatory extra literal. SDWA comparisons can write an SGPR, so do
// not admit their extended form.
inline unsigned vector_words(Word x) {
    const Word op = x >> 25, src = x & 511;
    switch (op) {
    case 63: // VOP1
        switch ((x >> 9) & 255) {
        case 1: case 8: case 32: case 35: case 42: case 46: case 51: case 56: break;
        default: return 0;
        }
        break;
    case 62: // VOPC, implicit VCC
        switch ((x >> 17) & 255) {
        case 1: case 6: case 194: break;
        default: return 0;
        }
        break;
    case 1: case 3: case 4: case 5: case 8: case 16: case 47: // VOP2
        if (src == 249) return 2; // SDWA
        break;
    case 31: break;
    default: return 0;
    }
    if (src == 255) return 2;
    return src <= 208 || (src >= 240 && src <= 248) || src >= 256 ? 1 : 0;
}
} // namespace sampler_detail

// The span starts at the verified fragment entry. Follow the RDNA subset
// in AnyPS5 7251c7a8 RdnaDecoder through S_ENDPGM, including the suffix
// after the sample so an unrecognized back edge cannot invalidate the
// proof. Constant definitions must all be local to the sample's block.
inline std::vector<std::array<Word,4>> indexed_sampler_constants(std::span<const uint8_t> code) {
    if (code.size() % 4) return {};
    const auto count = code.size() / 4;
    auto word = [&](size_t i) {
        const auto p = code.data() + i * 4;
        return Word(p[0]) | Word(p[1]) << 8 | Word(p[2]) << 16 | Word(p[3]) << 24;
    };
    std::vector<std::array<Word,4>> result;
    std::array<std::optional<Word>,106> known{};
    std::bitset<108> pending, skipped;
    std::optional<size_t> join;
    for (size_t pc = 0; pc < count;) {
        if (join) {
            if (pc > *join) return {}; // Target landed inside an instruction.
            if (pc == *join) {
                join.reset();
                known = {};
                pending |= skipped;
            }
        }
        const Word x = word(pc++);
        if (!(x >> 31)) {
            const auto length = sampler_detail::vector_words(x);
            if (!length || length - 1 > count - pc) return {};
            pc += length - 1;
            continue;
        }
        if ((x >> 30) == 2) {
            const Word family = (x >> 23) & 127, dst = (x >> 16) & 127;
            const Word op = (x >> 8) & 255, src = x & 255;
            if (family == 127) { // SOPP
                switch (dst) {
                case 0: case 0x20: break; // NOP, INST_PREFETCH
                case 1:
                    if (join || (x & 65535)) return {};
                    return result;
                case 8: { // CBRANCH_EXECZ, single forward conditional
                    const auto distance = x & 65535;
                    if (join || !distance || distance >= 32768 || distance >= count - pc) return {};
                    join = pc + distance;
                    skipped = pending;
                    known = {};
                    break;
                }
                case 12: // WAITCNT lgkmcnt(0)
                    if (!(op & 63)) pending.reset();
                    break;
                default: return {};
                }
                continue;
            }
            if (family == 125 && (op == 4 || op == 10 || op == 36)) {
                // MOV_B64, WQM_B64 and AND_SAVEEXEC_B64. Do not propagate
                // scalar constants across these wide or EXEC operations.
                if (src > 127) return {};
                known = {};
                continue;
            }
            if (family == 125 && op == 3 && dst == 124 && src < 106) continue; // MOV_B32 M0
            if (dst >= known.size()) return {};
            std::optional<Word> value;
            if (family == 125 && op == 3) { // MOV_B32
                if (src == 255) {
                    if (pc == count) return {};
                    value = word(pc++);
                } else if (src > 127) {
                    value = sampler_detail::integer(src);
                    if (!value) return {};
                }
            } else if (family == 96) { // MOVK_I32
                value = Word(int32_t(int16_t(x & 65535)));
            } else if (family == 36) { // BFM_B32
                const auto width = sampler_detail::integer(src), shift = sampler_detail::integer(op);
                if (!width || !shift) return {};
                value = ((Word{1} << (*width & 31)) - 1) << (*shift & 31);
            } else return {};
            known[dst] = pending[dst] ? std::nullopt : value;
            continue;
        }
        const Word family = x >> 26;
        if (family == 0x32 && ((x >> 16) & 3) <= 1) continue; // VINTRP
        if (pc == count) return {};
        const Word y = word(pc++);
        if (family == 0x3e) continue; // EXP
        if (family == 0x35) { // VOP3 MAC_F32, MAD_F32
            const Word op = (x >> 16) & 1023;
            if (op != 0x11f && op != 0x141) return {};
            if (op == 0x11f && ((y >> 18) & 511)) return {};
            bool literal = false;
            for (unsigned shift : {0,9,18}) {
                const Word src = (y >> shift) & 511;
                if (src == 255) literal = true;
                else if (src > 208 && src < 256 && (src < 240 || src > 248)) return {};
            }
            if (literal && pc++ == count) return {};
            continue;
        }
        if (family == 0x3d) { // S_LOAD_DWORD[Xn], S_BUFFER_LOAD_DWORD[Xn]
            const Word op = (x >> 18) & 255, dst = (x >> 6) & 127;
            if ((op > 4 && op < 8) || op > 12 || (x & 0x3e000) || (y >> 25) != 125) return {};
            const Word width = 1u << (op & 7);
            if (dst + width > pending.size() || 2 * (x & 63) + (op < 8 ? 2 : 4) > 108) return {};
            for (Word i = dst; i < dst + width; ++i) {
                pending.set(i);
                if (i < known.size()) known[i].reset();
            }
            continue;
        }
        if (family != 0x3c) return {};
        // MIMG, contiguous addresses only, no NSA, D16 or status VGPR.
        const Word op = (x >> 18) & 127, dim = (x >> 3) & 7, mask = (x >> 8) & 15;
        const Word texture = ((y >> 16) & 31) * 4, sampler = ((y >> 21) & 31) * 4;
        if ((x & 0x0203f0c7) || y >> 26 || !mask || (dim != 1 && dim != 5) ||
            texture + 8 > known.size() || (y & 255) + (dim == 1 ? 2 : 3) > 256 ||
            ((y >> 8) & 255) + std::popcount(mask) > 256) return {};
        if (op == 0 || op == 0x20) continue; // IMAGE_LOAD or ordinary IMAGE_SAMPLE
        if (op != 0x27 || sampler + 4 > known.size() ||
            (sampler < texture + 8 && texture < sampler + 4)) return {};
        std::array<Word,4> descriptor{};
        for (size_t i = 0; i < descriptor.size(); ++i) {
            if (!known[sampler+i]) return {};
            descriptor[i] = *known[sampler+i];
        }
        result.push_back(descriptor);
    }
    return {}; // Missing terminator.
}
} // namespace ps5::gpu
