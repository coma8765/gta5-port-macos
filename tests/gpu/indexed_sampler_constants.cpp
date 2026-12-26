#include "gpu/indexed_sampler_constants.hpp"
#include <stdexcept>

using namespace ps5::gpu;

namespace {
using Program = std::vector<Word>;
using Samplers = std::vector<std::array<Word,4>>;

void check(bool ok) {
    if (!ok) throw std::runtime_error("indexed sampler proof mismatch");
}

constexpr Word scalar(Word family) { return (1u << 31) | (family << 23); }
constexpr Word control(Word op, Word imm = 0) { return scalar(127) | op << 16 | imm; }
constexpr Word end = control(1);
constexpr Word mov(Word dst, Word src) { return scalar(125) | dst << 16 | 3u << 8 | src; }
constexpr Word movk(Word dst, Word imm) { return scalar(96) | dst << 16 | imm; }
constexpr Word bfm(Word dst, Word width, Word shift) {
    return scalar(36) | dst << 16 | (128 + shift) << 8 | (128 + width);
}
constexpr Word smem(Word dst) { return (0x3du << 26) | 2u << 18 | dst << 6; }
constexpr Word offset = 125u << 25;
constexpr Word image = (0x3cu << 26) | 0x27u << 18 | 3u << 8 | 1u << 3;
constexpr Word operands(Word base) { return (base / 4) << 21 | (32 / 4) << 16; }
constexpr Word mad = (0x35u << 26) | 0x141u << 16;
constexpr Word mad_literal = 255u | 256u << 9 | 257u << 18;

Program block(Word base) {
    return {mov(base + 2,255), 0x13579bdf, mov(base + 3,128),
            movk(base,0xffed), bfm(base + 1,3,6),
            image, operands(base), end};
}

Samplers decode(const Program& p, size_t trim = 0) {
    return indexed_sampler_constants({reinterpret_cast<const uint8_t*>(p.data()), p.size()*4 - trim});
}

void definitions() {
    const Samplers expected{{0xffffffed,0x1c0,0x13579bdf,0}};
    for (Word base : {0u,12u,56u,100u}) check(decode(block(base)) == expected);
    auto nested = block(12);
    nested.insert(nested.begin()+5,{control(8,4),control(8,2),mov(44,128),mov(45,128),mov(46,128)});
    check(decode(nested)==expected);
    nested[7]=mov(12,128);
    check(decode(nested).empty());
    nested[7]=mov(44,128);
    nested[6]=control(8,5); // Crossing rather than nested targets.
    check(decode(nested).empty());
    auto mixed = block(12);
    mixed.insert(mixed.end()-1,{image,operands(24),32u<<25,control(2,1),
                                image|2u,operands(12),15});
    check(decode(mixed)==Samplers{expected.front(),expected.front()});
    mixed[mixed.size()-2]=256;
    check(decode(mixed).empty());
    auto arithmetic = block(12);
    arithmetic.insert(arithmetic.begin(),{scalar(38)|107u<<16|144u<<8|106u,
        scalar(2)|106u<<16|255u<<8|107u,0x950u,scalar(111)|107u<<16|0x930u,
        smem(20),106u<<25,control(12),0x7e0c0d05u,0xd5480005u,0x022d2102u});
    check(decode(arithmetic)==expected);
    arithmetic[1]=scalar(2)|12u<<16|255u<<8|107u;
    check(decode(arithmetic).empty());
    auto p = block(12);
    p.insert(p.begin()+5,{smem(16),offset,control(12),smem(20),offset});
    p.insert(p.end()-1,{smem(12),offset}); // An overwrite after use is harmless.
    check(decode(p) == expected);
    p = block(12);
    p[2] = mov(15,194);
    p[4] = bfm(13,33,63);
    check(decode(p) == Samplers{{0xffffffed,0x80000000,0x13579bdf,0xfffffffe}});
    p = block(12);
    p.insert(p.begin()+5,{mov(12,132),image,operands(12),movk(12,9)});
    check(decode(p) == Samplers{{4,0x1c0,0x13579bdf,0},{9,0x1c0,0x13579bdf,0}});

    for (Word i = 12; i < 16; ++i) {
        p = block(12);
        p.insert(p.begin()+5,mov(i,28)); // Dynamic definition
        check(decode(p).empty());
    }
    p = block(12);
    p.insert(p.begin()+5,{smem(12),offset,control(12)});
    check(decode(p).empty());
    p = block(12);
    p.insert(p.begin(),{smem(12),offset,control(12,1u << 8)});
    check(decode(p).empty()); // Potential late clobber
    p[2] = control(12);
    check(decode(p) == expected);
    p = block(12);
    p[4] &= ~Word(255); // Nonconstant width
    check(decode(p).empty());
    check(decode(block(32)).empty()); // T# overlap
    check(decode(block(104)).empty()); // VCC aliases the final pair
}

void loop_constants() {
    constexpr Word cmp = scalar(126) | (4u<<16) | (24u<<8) | 22;
    constexpr Word add = scalar(2) | (22u<<16) | (129u<<8) | 22;
    constexpr Word read = (0x35u<<26) | (0x360u<<16);
    constexpr Word write = (0x35u<<26) | (0x361u<<16);
    constexpr Word sample3d = (0x3cu<<26) | (0x20u<<18) | (7u<<8) | (2u<<3);
    auto p = block(12);
    p.resize(5);
    // Only the preamble defines the sampler. The two dynamic branches
    // may bypass either sample, and the final branch repeats the loop.
    p.insert(p.end(),{
        cmp,control(4,14),                          // 5..6, exit at 21
        write|12,22|(130u<<9),                     // 7..8, vector destination
        read|26,258|(130u<<9),                      // 9..10
        sample3d,operands(24),                      // 11..12
        control(6,2),image,operands(12),            // 13..15
        control(8,2),image,operands(12),            // 16..18
        add,control(2,uint16_t(-16)),end});         // 19..21
    const auto expected = decode(block(12)).front();
    check(decode(p)==Samplers{expected,expected});
    auto reject = [&](size_t index,Word word) {
        auto bad=p;
        bad[index]=word;
        check(decode(bad).empty());
    };
    reject(6,control(4,3)); // Readlane second word
    reject(6,control(4,15)); // Beyond END
    reject(13,control(2,2)); // Unreachable first sample
    reject(20,control(2,uint16_t(-17))); // Into defining prefix
    reject(20,control(2,uint16_t(-6))); // Operand, not instruction
    reject(20,control(2,uint16_t(-1))); // Self-loop
    reject(9,read|12);
    reject(10,22|(130u<<9)); // Invalid readlane source
    reject(19,movk(14,1)); // Clobber after use on a back edge
    reject(19,scalar(11)|(12u<<16)|(128u<<8)|126); // S_CSELECT_B64
    reject(19,scalar(2)|(13u<<16)|(129u<<8)|22);
    auto load = p;
    load[17] = smem(12);
    load[18] = offset;
    check(decode(load).empty());
    auto late = p;
    late[19] = mov(15,128); // Even an identical write is outside this proof.
    check(decode(late).empty());
}

void boundaries() {
    const auto original = block(12);
    const auto expected = decode(original);
    auto p = original;
    // Branch skips a complete block. The literal of a vector instruction
    // resembles a control operation and must never be executed.
    p.insert(p.begin(),{control(8,10),mad,mad_literal,end});
    check(decode(p) == expected);
    for (Word target : {1u,2u,4u,5u,6u,7u,8u,9u,11u,65535u}) {
        p[0] = control(8,target);
        check(decode(p).empty());
    }
    p = original;
    p.insert(p.begin()+3,control(8,4));
    check(decode(p).empty()); // Cannot cross a block boundary
    p = original;
    p.insert(p.end()-1,control(8,65531));
    check(decode(p).empty()); // Later back edge
    p = original;
    p.insert(p.begin()+3,{mad,mad_literal}); // MOVK absorbed as a literal
    check(decode(p).empty());
    p = original;
    p.insert(p.begin()+3,mov(25,255));
    check(decode(p).empty()); // Hidden scalar definition
    for (Word invalid : {control(2,1), Word(0xffffffff), scalar(125) | 0x20u << 8}) {
        p = original;
        p.insert(p.end()-1,invalid);
        check(decode(p).empty());
    }
    p = original;
    p[6] = operands(20);
    check(decode(p).empty());
    p = original;
    p[5] |= 2; // NSA
    check(decode(p).empty());
    for (size_t n = 1; n <= original.size()*4; ++n) check(decode(original,n).empty());
    check(decode({mad,mad_literal}).empty());
    check(decode({mov(0,255)}).empty());
    check(decode({smem(0)}).empty());
    check(decode({end,image,operands(12)}).empty());
}
} // namespace

int main() {
    definitions();
    loop_constants();
    {
        auto shifted = block(12);
        shifted[0] = scalar(30) | (14u<<16) | (152u<<8) | 133;
        shifted.erase(shifted.begin()+1);
        auto constants = decode(shifted);
        check(constants.size() == 1 && constants[0][2] == (5u<<24));
        shifted[0] &= ~Word(255);
        check(decode(shifted).empty());
        auto conditional = block(12);
        conditional.insert(conditional.begin()+5,{control(8,1),mov(44,128)});
        check(decode(conditional) == decode(block(12)));
        conditional[6] = mov(12,128);
        check(decode(conditional).empty());
        auto sdwa = block(12);
        sdwa.insert(sdwa.begin()+5,{(62u<<25) | (1u<<17) | 249u,0x8000u | (12u<<8)});
        check(decode(sdwa).empty());
        sdwa[6] = 0x8000u | (44u<<8);
        check(decode(sdwa) == decode(block(12)));
    }
    boundaries();
}
