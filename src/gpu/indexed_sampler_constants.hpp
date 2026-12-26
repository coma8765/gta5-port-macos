#pragma once

#include "gpu/commands.hpp"
#include <algorithm>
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
// no mandatory extra literal. The caller separately invalidates scalar
// destinations for extended comparisons.
inline unsigned vector_words(Word x) {
    const Word op = x >> 25, src = x & 511;
    switch (op) {
    case 63: // VOP1
        switch ((x >> 9) & 255) {
        case 1: case 6: case 7: case 8: case 37: case 39: case 32: case 33: case 35: case 36:
        case 42: case 46: case 51: case 53: case 54: case 56: break;
        default: return 0;
        }
        break;
    case 62: // VOPC, implicit VCC
        switch ((x >> 17) & 255) {
        case 1: case 4: case 6: case 13: case 130: case 194: case 197: break;
        default: return 0;
        }
        break;
    case 1: case 3: case 4: case 5: case 8: case 15: case 16: case 27: case 47: // VOP2
        if (src == 249) return 2; // SDWA
        break;
    case 31: break;
    case 32: case 33: // V_MADMK_F32 / V_MADAK_F32 always consume K.
        return src <= 208 || (src >= 240 && src <= 248) || src >= 256 ? 2 : 0;
    default: return 0;
    }
    if (src == 255 || src == 249) return 2;
    return src <= 208 || (src >= 240 && src <= 248) || src >= 256 ? 1 : 0;
}
} // namespace sampler_detail

// The span starts at the verified fragment entry. Follow the RDNA subset
// in AnyPS5 7251c7a8 RdnaDecoder through S_ENDPGM, including the suffix
// after the sample so an unrecognized back edge cannot invalidate the
// proof. A branch join retains only constants shared by both paths.
inline std::vector<std::array<Word,4>> indexed_sampler_constants(std::span<const uint8_t> code) {
    if (code.size() % 4) return {};
    const auto count = code.size() / 4;
    auto word = [&](size_t i) {
        const auto p = code.data() + i * 4;
        return Word(p[0]) | Word(p[1]) << 8 | Word(p[2]) << 16 | Word(p[3]) << 24;
    };
    std::vector<std::array<Word,4>> result;
    std::array<std::optional<Word>,106> known{};
    std::bitset<108> pending;
    struct Join {
        size_t target;
        decltype(known) incoming;
        decltype(pending) skipped;
    };
    std::vector<Join> joins;
    // A scalar compare can head nested loops. From that point on, retain
    // only constants defined before the loop and never written in its
    // entire suffix. No branch may re-enter the defining prefix.
    enum class Boundary : uint8_t { unknown, target, seen };
    std::vector<Boundary> loop;
    std::bitset<106> sampled;
    bool fallthrough = true;
    auto invalidate_pair = [&](Word dst) {
        for (Word i=dst; i<dst+2 && i<known.size(); ++i) known[i].reset();
    };
    for (size_t pc = 0; pc < count;) {
        while (!joins.empty() && pc >= joins.back().target) {
            const auto& join = joins.back();
            if (pc != join.target) return {}; // Target inside an instruction.
            for (size_t i=0;i<known.size();++i)
                if (known[i] != join.incoming[i]) known[i].reset();
            pending |= join.skipped;
            joins.pop_back();
        }
        if (!loop.empty()) {
            if (!fallthrough && loop[pc] != Boundary::target) return {};
            loop[pc] = Boundary::seen;
            fallthrough = true;
        }
        const Word x = word(pc++);
        if (!(x >> 31)) {
            const auto length = sampler_detail::vector_words(x);
            if (!length || length - 1 > count - pc) return {};
            // RdnaVectorOpDecoder::decodeVopcSdwaFields. An explicit
            // scalar result invalidates both halves of a wave mask.
            if (x >> 25 == 62 && (x & 511) == 249 && (word(pc) & 0x8000))
                invalidate_pair((word(pc) >> 8) & 127);
            pc += length - 1;
            continue;
        }
        if ((x >> 30) == 2) {
            const Word family = (x >> 23) & 127, dst = (x >> 16) & 127;
            const Word op = (x >> 8) & 255, src = x & 255;
            if (family == 126 && (dst == 1 || dst == 4) && src <= 208 && op <= 208) {
                // S_CMP_LG_I32 / S_CMP_LT_I32 write SCC only.
                if (loop.empty()) {
                    if (!joins.empty() || !result.empty()) return {};
                    loop.resize(count);
                    loop[pc-1] = Boundary::seen;
                }
                continue;
            }
            if (family == 127) { // SOPP
                if (!loop.empty() && (dst == 2 || dst == 4 || dst == 6 || dst == 8)) {
                    // RdnaScalarOpDecoder: signed SOPP displacement from
                    // next instruction. Validate forward targets at EOF,
                    // backward targets against already decoded boundaries.
                    const auto distance = int16_t(x & 65535);
                    if (!distance || distance == -1 || (distance < 0 && size_t(-distance) > pc)) return {};
                    const size_t target = distance < 0 ? pc - size_t(-distance) : pc + size_t(distance);
                    if (target >= count) return {};
                    if (target < pc) {
                        if (loop[target] != Boundary::seen) return {};
                    } else loop[target] = Boundary::target;
                    fallthrough = dst != 2;
                    continue;
                }
                switch (dst) {
                case 0: case 0x20: break; // NOP, INST_PREFETCH
                case 1:
                    if (!joins.empty() || (x & 65535)) return {};
                    if (std::find(loop.begin(),loop.end(),Boundary::target) != loop.end()) return {};
                    for (size_t i=0; i<known.size(); ++i)
                        if (sampled[i] && !known[i]) return {};
                    return result;
                case 8: { // CBRANCH_EXECZ, nested forward conditionals
                    const auto distance = x & 65535;
                    if (!distance || distance >= 32768 || distance >= count - pc ||
                        joins.size() >= 16 || (!joins.empty() && pc+distance > joins.back().target)) return {};
                    // Carry only complete, aligned sampler definitions into
                    // the conditional. Never assemble a partial descriptor
                    // from definitions on opposite sides of a branch.
                    for (size_t base=0; base+4<=known.size(); base+=4) {
                        auto first = known.begin()+base;
                        if (!std::all_of(first,first+4,[](auto v) { return v.has_value(); }))
                            std::fill_n(first,4,std::nullopt);
                    }
                    joins.push_back({pc+distance,known,pending});
                    break;
                }
                case 12: // WAITCNT lgkmcnt(0)
                    if (!(op & 63)) pending.reset();
                    break;
                default: return {};
                }
                continue;
            }
            if (family == 125 && (op == 4 || op == 10 || op == 36 || op == 55)) {
                // MOV_B64, WQM_B64 and SAVEEXEC variants only modify
                // their destination pair and possibly EXEC/SCC.
                if (src > 127) return {};
                invalidate_pair(dst);
                continue;
            }
            if ((family == 15 || family == 17 || family == 21) && src < 128 && op < 128) { // AND/OR/ANDN2_B64
                invalidate_pair(dst);
                continue;
            }
            if (family == 125 && op == 3 && dst == 124 && src < 106) continue; // MOV_B32 M0
            if (family == 125 && op == 3 && (dst == 106 || dst == 107) && src == 255) {
                if (pc++ == count) return {};
                continue; // MOV_B32 literal to VCC
            }
            // Scalar address arithmetic on VCC does not define a user
            // SGPR. Consume the single optional SOP2 literal in full.
            if (dst==106 || dst==107) {
                if (family==111) continue; // S_ADDK_I32
                if (family==2 || family==38) { // S_ADD_I32, S_MUL_I32
                    if ((src==255 || op==255) && pc++==count) return {};
                    continue;
                }
            }
            if (family == 11 && src <= 208 && op <= 208) { // S_CSELECT_B64
                invalidate_pair(dst);
                continue;
            }
            if (dst >= known.size()) return {};
            if (!loop.empty() && family == 2 && src <= 208 && op <= 208) { // S_ADD_I32
                known[dst].reset();
                continue;
            }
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
            } else if (family == 30) { // S_LSHL_B32, inline constants only
                const auto bits = sampler_detail::integer(src), shift = sampler_detail::integer(op);
                if (!bits || !shift) return {};
                value = *bits << (*shift & 31);
            } else if (family == 36) { // BFM_B32
                const auto width = sampler_detail::integer(src), shift = sampler_detail::integer(op);
                if (!width || !shift) return {};
                value = ((Word{1} << (*width & 31)) - 1) << (*shift & 31);
            } else return {};
            known[dst] = !loop.empty() || pending[dst] ? std::nullopt : value;
            continue;
        }
        const Word family = x >> 26;
        if (family == 0x32 && ((x >> 16) & 3) <= 1) continue; // VINTRP
        if (pc == count) return {};
        const Word y = word(pc++);
        if (family == 0x3e) continue; // EXP
        if (family == 0x35) { // VOP3 MAC_F32, MAD_F32
            const Word op = (x >> 16) & 1023;
            if (op == 0x360 || op == 0x361) { // V_READLANE / V_WRITELANE_B32
                // Readlane reads a VGPR and defines a scalar register.
                // Writelane reads scalar sources and defines a VGPR.
                if ((x & 0xff00) || y >> 18 || ((y >> 9) & 511) > 208 ||
                    (op == 0x360 ? (y & 511) < 256 : (y & 511) > 208)) return {};
                const auto dst = x & 255;
                if (op == 0x360) {
                    if (dst >= known.size()) return {};
                    known[dst].reset();
                }
            } else if (op != 0x11f && op != 0x141 && op != 0x148 && op != 0x101 &&
                       op != 0x12f && op != 0x151 && op != 0x157 && op != 0x36d) return {};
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
            if ((op > 4 && op < 8) || op > 12 || (x & 0x3e000) ||
                ((y >> 25) != 125 && (y >> 25) != 106 && (y >> 25) != 107)) return {};
            const Word width = 1u << (op & 7);
            if (dst + width > pending.size() || 2 * (x & 63) + (op < 8 ? 2 : 4) > 108) return {};
            for (Word i = dst; i < dst + width; ++i) {
                pending.set(i);
                if (i < known.size()) known[i].reset();
            }
            continue;
        }
        if (family != 0x3c) return {};
        // One NSA word may supply the second 2D coordinate. It does
        // not change the SGPR bases in the second instruction word.
        if (x & 6) {
            if ((x & 6) != 2 || ((x >> 3) & 7) != 1 || pc == count || word(pc++) > 255) return {};
        }
        const Word op = (x >> 18) & 127, dim = (x >> 3) & 7, mask = (x >> 8) & 15;
        const Word texture = ((y >> 16) & 31) * 4, sampler = ((y >> 21) & 31) * 4;
        if ((x & 0x0203f0c1) || y >> 26 || !mask || (dim != 1 && dim != 5 && !(dim == 2 && op == 0x20)) ||
            texture + 8 > known.size() || (y & 255) + (dim == 1 ? 2 : 3) > 256 ||
            ((y >> 8) & 255) + std::popcount(mask) > 256) return {};
        if (op == 0 || op == 0x20) continue; // IMAGE_LOAD or ordinary IMAGE_SAMPLE
        if (op != 0x27 || sampler + 4 > known.size() ||
            (sampler < texture + 8 && texture < sampler + 4)) return {};
        // A sample with no proven scalar constants contributes no
        // descriptor. Its binding still needs independent table proof.
        if (std::none_of(known.begin()+sampler,known.begin()+sampler+4,
                         [](auto value){ return value.has_value(); })) continue;
        std::array<Word,4> descriptor{};
        for (size_t i = 0; i < descriptor.size(); ++i) {
            if (!known[sampler+i]) return {};
            if (!loop.empty()) sampled.set(sampler+i);
            descriptor[i] = *known[sampler+i];
        }
        result.push_back(descriptor);
    }
    return {}; // Missing terminator.
}
} // namespace ps5::gpu
