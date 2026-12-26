#include "gpu/indexed_sampler_constants.hpp"
#include "gpu/indexed_sampler_state.hpp"
#include <stdexcept>
#include <string_view>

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

void block_constants() {
    // SMEM on one incoming edge, plus a conditional second exit after
    // the sample. All four definitions belong to the same basic block.
    auto p = block(12);
    const auto expected = decode(p);
    p.insert(p.begin(),{control(5,2),smem(12),offset,control(12)});
    p.insert(p.begin()+9,{0xe0302000,0x80000000, // BUFFER_LOAD_DWORD
                          0xd54b0001,0x040e0100}); // V_FMA_F32
    p.insert(p.end()-1,control(7,1));
    p.insert(p.end(),{0xf8000941,0,end});
    check(decode(p)==expected);
    auto reject = [&](size_t index,Word x) {
        auto changed=p;
        changed[index]=x;
        check(decode(changed).empty());
    };
    reject(0,control(5,4)); // Enters MOV_B32 literal
    reject(0,control(5,5)); // Skips first MOV
    reject(0,control(5,9)); // MUBUF operand
    reject(3,control(12,1u<<8)); // Pending on only one path
    reject(15,control(7,uint16_t(-10))); // Loop enters after a definition
    reject(15,control(7,2)); // Targets the second EXP word
    reject(11,0xd560000c); // Invalid readlane
    reject(11,0xffffffff);
    reject(19,control(0));
    auto loop=p;
    loop.resize(15);
    loop.insert(loop.end(),{smem(12),offset,control(5,uint16_t(-14)),end});
    check(decode(loop).empty()); // A pending load on the back edge
    loop[17]=control(5,uint16_t(-15)); // Enter at waitcnt instead
    check(decode(loop)==expected);
    auto array=p;
    array[13]=(image & ~Word(56)) | (5u<<3) | 2u;
    array.insert(array.begin()+15,0x070d);
    check(decode(array)==expected);
    array[15]|=1u<<16;
    check(decode(array).empty());
    auto lane=p;
    lane[11]=0xd760000c;
    lane[12]=258|(130u<<9);
    check(decode(lane).empty()); // V_READLANE overwrites s12
    lane[11]=0xd7600010;
    check(decode(lane)==expected);
}

void cube_constants() {
    // Independent bases. A literal and an inline shift define the two
    // filter words. Cube coordinate arithmetic only modifies VGPRs.
    constexpr Word cube = (image & ~Word(56)) | (3u<<3);
    constexpr Word cmpx = (62u<<25) | (209u<<17) | 249u;
    Program p{
        mov(15,128),movk(12,0x92),bfm(13,12,12),scalar(30)|(14u<<16)|(152u<<8)|133,
        scalar(27)|(20u<<16)|(8u<<8)|6, // S_NOR_B64
        cmpx,0x8000u|(22u<<8),scalar(126)|(4u<<16)|(130u<<8)|2,
        image,operands(12),control(5,1),mov(10,128),
        mov(18,255),0xa500000,mov(19,128),movk(16,0x92),bfm(17,12,12)
    };
    for (Word op=0x144; op<=0x147; ++op)
        p.insert(p.end(),{(0x35u<<26)|(op<<16)|4,256u|(257u<<9)|(258u<<18)});
    p.insert(p.end(),{cube,operands(16)|253u,end});
    const std::array<Word,4> first{0x92,0xfff000,0x5000000,0};
    const std::array<Word,4> second{0x92,0xfff000,0xa500000,0};
    check(decode(p)==Samplers{first,second});
    for (auto i : {3,4,6}) {
        auto q=p;
        if (i==3) q[i]&=~255u; // No proof of the shifted source.
        if (i==4) q[i]=scalar(27)|(14u<<16)|(8u<<8)|6;
        if (i==6) q[i]=0x8000u|(12u<<8); // SDWA destination aliases s12.
        check(decode(q)==Samplers{second});
    }
    auto skipped=p;
    skipped[10]=control(5,3);
    check(decode(skipped)==Samplers{first});
    p[p.size()-2]=operands(16)|254u; // Three VGPR coordinates must fit.
    check(decode(p).empty());
}

void sampler_states() {
    auto expect = [](Word mode, Word filters, IndexedSamplerState expected) {
        const auto s = indexed_sampler_state({mode,0xfff000,filters,0});
        check(s.wrap == expected.wrap && s.r_wrap == expected.r_wrap &&
              s.linear == expected.linear && s.mip_linear == expected.mip_linear &&
              s.anisotropy == expected.anisotropy && s.bias == expected.bias &&
              s.transparent_border == expected.transparent_border);
    };
    expect(0x600,0x06f00000,{true,true,true,false,8,0});
    expect(0x600,0x06f03fb4,{true,true,true,false,8,-19.f/64});
    expect(0x692,0x06f03fb4,{false,false,true,false,8,-19.f/64});
    expect(0x0b6,0x06500000,{false,false,true,false,1,0,true});
    expect(0x092,0x06500000,{false,false,true,false,1,0});
    expect(0x092,0x05500000,{false,false,true,false,1,0});
    expect(0x000,0x06500000,{true,true,true,false,1,0});
    expect(0x000,0x0a500000,{true,true,true,true,1,0});
    expect(0x600,0x05000000,{true,true,false,false,1,0});
    expect(0x812,0x05000000,{false,true,false,false,1,0});
    expect(0x092,0x05000000,{false,false,false,false,1,0});
    expect(0x812,0x06f00000,{false,true,true,false,16,0});
    expect(0x600,0x06f00f00,{true,true,true,false,8,15});
    expect(0x600,0x06f03100,{true,true,true,false,8,-15});
    auto reject = [](std::array<Word,4> d) {
        try { (void)indexed_sampler_state(d); }
        catch (const Error& e) {
            check(std::string_view(e.reason) == "unsupported_indexed_sampler");
            return;
        }
        check(false);
    };
    for (Word filters : {0x05000001u,0x05100000u,0x06f00001u,0x06f03fffu,0x06f00f04u,0x06f030fcu,
                         0x06f01000u,0x06f03000u,0x06f02000u,0x06d00000u,
                         0x02f00000u,0x0ef00000u,0x07f00000u,0x06a00000u})
        reject({0x600,0xfff000,filters,0});
    for (Word bit = 14; bit < 32; ++bit)
        if (bit < 20 || bit >= 28) reject({0x600,0xfff000,0x06f00000u | (1u<<bit),0});
    for (Word mode : {0x001u,0x080u,0xa00u,0x1000u,0x80000000u})
        reject({mode,0xfff000,0x06f00000,0});
    for (Word mode : {0x096u,0x0b2u,0x1b6u}) // mixed U/V or border on R
        reject({mode,0xfff000,0x06500000,0});
    for (Word type : {1u,2u,3u})
        reject({0xb6,0xfff000,0x06500000,type<<30});
    reject({0,0xfff001,0x06500000,0});
    reject({0,0xfff000,0x06500000,1});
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
    sampler_states();
    block_constants();
    cube_constants();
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
