#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 32768, end = data + 4096;
using Lanes = std::array<uint64_t, 4>;
using Bytes = std::array<uint8_t, 32>;
constexpr auto bits(double x) { return std::bit_cast<uint64_t>(x); }
constexpr uint64_t sign = 1ULL << 63, tiny = 1ULL << 52;
constexpr uint32_t scoped = 0x9fc0;

struct Cases {
    Engine& cpu;
    uint64_t next = code;

    void probe(std::vector<uint8_t> op, Lanes a, Lanes b, uint32_t mode,
               Lanes expected, uint32_t flags, uint64_t rax = UINT64_MAX, uint64_t rcx = 0,
               std::string_view fault = {}, unsigned indexed_width = 0, bool fault_at_base = false) {
        const auto pc = next;
        next += 64;
        const auto width = indexed_width ? indexed_width : 8;
        const auto address = end - width + (fault == "read_unmapped");
        std::vector<uint8_t> bytes{
            0x0f, 0xae, 0x57, 64,        // ldmxcsr [rdi+64]
            0xc5, 0xfe, 0x6f, 7,         // vmovdqu ymm0, [rdi]
            0xc5, 0xfe, 0x6f, 0x4f, 32,  // vmovdqu ymm1, [rdi+32]
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), op.begin(), op.end());
        bytes.insert(bytes.end(), {0xc5, 0xfe, 0x7f, 7, 0xcc});
        cpu.write(pc, bytes);
        cpu.write(data, std::bit_cast<Bytes>(a));
        cpu.write(data + 32, std::bit_cast<Bytes>(b));
        cpu.write(data + 64, std::bit_cast<std::array<uint8_t,4>>(mode));
        cpu.write(address, std::span<const uint8_t>(std::bit_cast<Bytes>(b)).first(end-address));
        const auto id = cpu.create({.rip = pc, .rax = UINT64_MAX, .rdi = data, .rsi = address,
                                    .rdx = address - 108 - 3, .rcx = indexed_width ? 3u : 0u});
        const auto result = cpu.run(id, 16, std::chrono::steady_clock::now() + 3s);
        const auto mxcsr = cpu.jump_state(id).mxcsr;
        Bytes output{};
        cpu.read(data, output);
        const bool ok = fault.empty()
            ? result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1
            : result.reason == Reason::fault && result.detail == fault && result.state.rip == entry &&
              (fault != "read_unmapped" || result.fault_address == (indexed_width && !fault_at_base ? end : address));
        if (ok && std::bit_cast<Lanes>(output) == expected && mxcsr == (mode | flags) &&
            result.state.rax == rax && result.state.rcx == rcx) return;
        std::fprintf(stderr, "case=%llu %s rip=%llx mxcsr=%x rax=%llx rcx=%llx\n",
                     (pc-code)/64, result.detail.c_str(), result.state.rip, mxcsr,
                     result.state.rax, result.state.rcx);
        throw std::runtime_error("scoped binary64 state");
    }

    void arithmetic() {
        probe({0xc5,0xfb,0x59,0x06}, {bits(2.5),11,12,13}, {bits(1.5)},
              0x9fa0, {bits(3.75),11}, 0);
        probe({
            0xc5,0xfb,0x59,0x06,      // vmulsd xmm0, xmm0, [rsi]
            0xc5,0xfb,0x2c,0xc0,      // vcvttsd2si eax, xmm0
            0xc5,0xfb,0x5c,0xc1,      // vsubsd xmm0, xmm0, xmm1
            0xc4,0xe1,0xfb,0x2c,0xc8, // vcvttsd2si rcx, xmm0
        }, {bits(2.5),11,12,13}, {bits(1.5)}, scoped | 4, {bits(2.25),11}, 0x20, 3, 2);
        // DAZ retains the sign. FTZ raises underflow and precision even for an exact subnormal.
        probe({0xc5,0xfb,0x59,0xc1}, {sign|1,2,3,4}, {bits(2)}, 0x1fc0, {sign,2}, 0);
        probe({0xc5,0xfb,0x58,0xc1}, {sign|1,2,3,4}, {sign}, scoped, {sign,2}, 0);
        probe({0xc5,0xfb,0x5c,0xc1}, {tiny,2,3,4}, {tiny+1}, scoped, {sign,2}, 0x30);
        probe({0xc5,0xfb,0x5e,0xc1}, {tiny,2,3,4}, {bits(2)}, 0x9f80, {0,2}, 0x30);
        probe({0xc5,0xfd,0x59,0xc1}, {tiny,sign|1,bits(2),bits(3)},
              {bits(0.5),bits(1),bits(5),bits(6)}, scoped, {0,sign,bits(10),bits(18)}, 0x30);
        probe({0xc5,0xf9,0x5a,0xc0}, {bits(0x1p-140),sign|1,3,4}, {}, scoped, {sign}, 0x30);
        probe({0xc5,0xfb,0x59,0x06}, {bits(2)}, {bits(3)}, 0x3fc0, {bits(2)}, 0,
              UINT64_MAX, 0, "unsupported_double_mxcsr");
    }

    void widen() {
        auto floats = [](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
            return std::bit_cast<Lanes>(std::array<uint32_t, 8>{a,b,c,d,1,2,3,4});
        };
        const auto values = floats(0x80000000, 0x3fc00000, 0xff800000, 0x7f800000);
        const Lanes result{sign, bits(1.5), 0xfff0000000000000, 0x7ff0000000000000};
        for (unsigned width : {8, 16}) {
            // VCVTPS2PD reads only half the output width at [rdx+rcx+108].
            const std::vector<uint8_t> op{0xc5,uint8_t(width == 8 ? 0xf8 : 0xfc),0x5a,0x44,0x0a,0x6c};
            const Lanes prior{1,2,3,4};
            probe(op, prior, values, scoped, width == 8 ? Lanes{sign, bits(1.5)} : result,
                  0, UINT64_MAX, 3, {}, width);
            probe(op, prior, values, scoped, prior, 0, UINT64_MAX, 3, "read_unmapped", width);
        }
        const std::vector<uint8_t> reg{0xc5,0xfc,0x5a,0xc0};
        const auto special = floats(1, 0x80000001, 0x7fc12345, 0xff823456);
        constexpr uint64_t quiet = 0x7ff82468a0000000, quieted = 0xfff8468ac0000000;
        for (unsigned mode : {0x1f80,0x3f80,0x5f80,0x7f80}) {
            probe(reg, special, {}, mode | 0x8020, {bits(0x1p-149),bits(-0x1p-149),quiet,quieted}, 3);
            probe(reg, special, {}, mode | 0x40, {0,sign,quiet,quieted}, 1);
        }
        // Narrow input ignores the signaling NaN in the inactive upper lanes.
        probe({0xc4,0xe1,0xf8,0x5a,0xc0}, special, {}, scoped, {0,sign}, 0);
        probe(reg, values, {}, 0x1f00, result, 0);
        probe(reg, special, {}, 0x1f00, special, 0, UINT64_MAX, 0, "unsupported_double_mxcsr");
        probe({0xc5,0xf4,0x5a,0xc0}, values, {}, scoped, values, 0, UINT64_MAX, 0, "invalid_instruction");
    }

    void round_packed() {
        // Both halves contain fractional lanes. The upper half also checks
        // negative zero, a subnormal, infinities and signaling NaN payloads.
        auto fp32 = [](std::array<uint32_t,8> x) { return std::bit_cast<Lanes>(x); };
        const auto source = fp32({0x40200000,0xc0600000,0x3fc00000,0xbf000000,
                                  0x80000001,0x7f800000,0xff800000,0xff812345});
        const auto floor = fp32({0x40000000,0xc0800000,0x3f800000,0xbf800000,
                                 0xbf800000,0x7f800000,0xff800000,0xffc12345});
        // Alias the destination and source, suppress precision but retain IE.
        probe({0xc4,0xe3,0x7d,0x08,0xc0,9}, source, {}, 0x1f84, floor, 1);
        probe({0xc4,0xe3,0xfd,0x08,0x06,1}, {}, source, 0x1f80, floor, 0x21,
              UINT64_MAX, 3, {}, 32);
        const Lanes inputs{bits(2.5),bits(-3.5),bits(1.5),bits(-0.5)};
        const Lanes expected[]{
            {bits(2),bits(-4),bits(2),sign},
            {bits(2),bits(-4),bits(1),bits(-1)},
            {bits(3),bits(-3),bits(2),sign},
            {bits(2),bits(-3),bits(1),sign}};
        for (uint8_t mode=0;mode<4;++mode) {
            probe({0xc4,0xe3,0x7d,0x09,0xc1,mode}, {}, inputs, 0x1f80, expected[mode], 0x20);
            probe({0xc4,0xe3,0xfd,0x09,0x06,0x0c}, {}, inputs, 0x1f80u | (mode<<13),
                  expected[mode], 0, UINT64_MAX, 3, {}, 32);
        }
        const Lanes special{1,sign|1,0x7ff0000000000001,0xfff8000000001234};
        probe({0xc4,0xe3,0x7d,0x09,0xc0,2}, special, {}, scoped,
              {0,sign,0x7ff8000000000001,0xfff8000000001234}, 1);
        probe({0xc4,0xe3,0x7d,0x09,0xc0,0}, inputs, {}, 0x0f80, inputs, 0,
              UINT64_MAX, 0, "unsupported_round_mxcsr");
        probe({0xc4,0xe3,0x7d,0x09,0xc0,8}, inputs, {}, 0x0f80, expected[0], 0);
        for (uint8_t op : {8,9}) {
            probe({0xc4,0xe3,0x7d,op,0x06,9}, inputs, {}, scoped, inputs, 0,
                  UINT64_MAX, 3, "read_unmapped", 32);
            probe({0xc4,0xe3,0x75,op,0xc0,9}, inputs, {}, scoped, inputs, 0,
                  UINT64_MAX, 0, "invalid_instruction");
        }
    }

    void fused_double() {
        // Two-source tests use the newly created context's zero xmm2 addend.
        const std::vector<uint8_t> scalar{0xc4,0xe2,0xf1,0xa9,0xc2};
        constexpr uint64_t inf=0x7ff0000000000000, largest=inf-1;
        probe(scalar, {tiny,11,12,13}, {bits(.5)}, 0x1fc0, {tiny/2,11}, 0);
        probe(scalar, {tiny,11,12,13}, {bits(.5)}, 0x9f84, {0,11}, 0x30);
        probe(scalar, {sign|tiny,11,12,13}, {bits(.5)}, scoped, {sign,11}, 0x30);
        probe(scalar, {1,11,12,13}, {bits(2)}, scoped, {0,11}, 0);
        probe(scalar, {1,11,12,13}, {inf}, scoped, {0xfff8000000000000,11}, 1);
        probe(scalar, {largest,11,12,13}, {bits(2)}, scoped, {inf,11}, 0x28);
        for (auto mode : {0xbfc0,0x9f40})
            probe(scalar, {bits(2)}, {bits(3)}, mode, {bits(2)}, 0, UINT64_MAX, 0, "unsupported_fma_mxcsr");
        // Sticky underflow must not flush the next exact normal lane.
        probe({0xc4,0xe2,0xf5,0xa8,0xc2}, {tiny,tiny,sign|tiny,bits(2)},
              {bits(.5),bits(1),bits(.5),bits(3)}, scoped, {0,tiny,sign,bits(6)}, 0x30);
        std::vector<uint8_t> high{
            0xc5,0x7e,0x6f,0xc8,       // vmovdqu ymm9, ymm0
            0xc5,0x7e,0x6f,0xc1,       // vmovdqu ymm8, ymm1
            0xc5,0xfe,0x6f,0xd1,       // vmovdqu ymm2, ymm1
            0xc4,0x62,0xb9,0xa9,0xca,  // vfmadd213sd xmm9, xmm8, xmm2
            0xc4,0xc1,0x7e,0x6f,0xc1}; // vmovdqu ymm0, ymm9
        const Lanes input{bits(1.75),11,12,13};
        probe(high, input, {bits(2)}, 0x9fe0, {bits(5.5),11}, 0);
        high.insert(high.end(), {0xc4,0xe3,0x79,0x0b,0xc0,9, // vroundsd xmm0,xmm0,xmm0,9
                                 0xc4,0xe1,0xfb,0x2c,0xc0}); // vcvttsd2si rax,xmm0
        probe(high, input, {bits(2)}, 0x9fe0, {bits(5),11}, 0, 5);
    }

    void compare_packed() {
        constexpr uint32_t all=UINT32_MAX, inf=0x7f800000, neg=0x80000000;
        using Floats=std::array<uint32_t,8>;
        const Floats lhs{0xc0000000,neg,inf,0x7fc12345,neg,0x3f800000,neg|1,inf};
        const Floats rhs{0xbf800000,0,inf,0,0,0x40000000,neg,neg|inf};
        const auto a=std::bit_cast<Lanes>(lhs), b=std::bit_cast<Lanes>(rhs);
        // Predicate truth table, indexed by the low four immediate bits.
        // Each bit represents one relation. DAZ makes lane 6 equal to -0.
        constexpr uint8_t lt=1, eq=2, gt=4, un=8;
        constexpr std::array<uint8_t,8> relations{lt,eq,eq,un,eq,lt,eq,gt};
        constexpr std::array<uint8_t,16> masks{
            eq,lt,lt|eq,un, lt|gt|un,eq|gt|un,gt|un,lt|eq|gt,
            eq|un,lt|un,lt|eq|un,0, lt|gt,eq|gt,gt,lt|eq|gt|un};
        auto signaling=lhs;
        signaling[3]=0x7f800001;
        for (bool wide : {false,true}) {
            const auto vex=uint8_t(wide ? 0xfc : 0xf8);
            for (uint8_t predicate=0; predicate<32; ++predicate) {
                Floats lanes{};
                for (size_t i=0;i<(wide ? 8u : 4u);++i)
                    if (masks[predicate&15] & relations[i]) lanes[i]=all;
                const auto expected=std::bit_cast<Lanes>(lanes);
                // The second group reverses quiet vs signaling behavior.
                const auto flags=((0x99996666u >> predicate)&1u);
                probe({0xc5,vex,0xc2,0xc1,predicate},a,b,scoped|4,expected,flags);
                probe({0xc5,vex,0xc2,0x06,uint8_t(predicate|0xe0)},a,b,scoped,expected,flags,
                      UINT64_MAX,3,{},wide ? 32 : 16);
                probe({0xc5,vex,0xc2,0xc1,predicate},std::bit_cast<Lanes>(signaling),b,scoped,expected,1);
            }
            probe({0xc5,vex,0xc2,0x06,5},a,b,scoped,a,0,UINT64_MAX,3,"read_unmapped",wide ? 32 : 16,true);
        }
        // VCMPNLTPS with RIP-relative addressing includes the final immediate in next RIP.
        std::vector<uint8_t> nlt{0xc5,0xf8,0xc2,0x05};
        const auto offset=std::bit_cast<std::array<uint8_t,4>>(uint32_t(data+32-(next+13+9)));
        nlt.insert(nlt.end(),offset.begin(),offset.end());
        nlt.push_back(5);
        probe(nlt,a,b,scoped,std::bit_cast<Lanes>(Floats{0,all,all,all}),1);
        const Floats less{all,0,0,0,0,all,0,0};
        auto denormal=less;
        denormal[6]=all;
        probe({0xc5,0xfc,0xc2,0xc1,17},a,b,0x1f80,std::bit_cast<Lanes>(denormal),2);
        probe({0xc5,0xfc,0xc2,0xc1,17},a,b,0x9f40,a,0,UINT64_MAX,0,"unsupported_packed_float_mxcsr");

        // Feed the low XMM mask into VTESTPS with a RIP-relative operand.
        // Lane 0 is less, while lane 1 is equal because +0 and -0 compare equal.
        std::vector<uint8_t> test{0xc5,0xf8,0xc2,0xc1,0x11,0xc4,0xe2,0x79,0x0e,0x05};
        const auto disp=std::bit_cast<std::array<uint8_t,4>>(uint32_t(data+32-(next+13+test.size()+4)));
        test.insert(test.end(),disp.begin(),disp.end());
        test.insert(test.end(),{0x0f,0x94,0xc0,0x0f,0x92,0xc1}); // setz al, setc cl
        probe(test,a,b,scoped,{all},0,UINT64_MAX-255,1);
    }

    void blend_double() {
        constexpr Lanes a{sign, 2, 3, 4}, b{5, 0x7ff0000000000001, 7, 8};
        for (bool wide : {false,true}) {
            const uint8_t vex = wide ? 0x7d : 0x79;
            const auto width = wide ? 32u : 16u;
            // High mask bits are ignored. Signaling NaNs move as raw bits.
            const Lanes expected{sign,b[1],wide ? 7u : 0u,wide ? 4u : 0u};
            probe({0xc4,0xe3,vex,0x0d,0xc1,0xf6},a,b,scoped,expected,0);
            const std::vector<uint8_t> mem{0xc4,0xe3,vex,0x0d,0x44,0x0a,108,0xf6};
            probe(mem,a,b,scoped,expected,0,UINT64_MAX,3,{},width);
            probe(mem,a,b,scoped,a,0,UINT64_MAX,3,"read_unmapped",width,true);
        }
        constexpr Lanes left{bits(4),bits(5),bits(6),bits(7)};
        constexpr Lanes right{bits(1),bits(2),bits(3),bits(8)};
        probe({0xc5,0xfb,0x10,0x47,8,0xc5,0xf9,0x16,0x47,16},left,right,scoped,
              {bits(5),bits(6)},0);
        const auto packed = std::bit_cast<Lanes>(std::array<float,8>{1,2,6,4});
        probe({
            0xc5,0xfd,0x6f,0xd0,           // vmovdqa ymm2, ymm0
            0xc4,0xe3,0x75,0x0d,0xca,4,   // vblendpd ymm1, ymm1, ymm2, 4
            0xc4,0xe2,0x7d,0x19,0x17,     // vbroadcastsd ymm2, [rdi]
            0xc4,0xe3,0x75,0x0d,0xca,8,   // vblendpd ymm1, ymm1, ymm2, 8
            0xc5,0xfb,0x10,0x47,8,         // vmovsd xmm0, [rdi+8]
            0xc5,0xf9,0x16,0x47,16,        // vmovhpd xmm0, xmm0, [rdi+16]
            0xc5,0xfd,0x5a,0xc9,           // vcvtpd2ps xmm1, ymm1
            0xc5,0xfd,0x6f,0xc1,           // vmovdqa ymm0, ymm1
        },left,right,scoped,packed,0);
    }

    void divide_packed() {
        constexpr uint32_t one=0x3f800000, two=0x40000000, half=0x3f000000;
        constexpr uint32_t inf=0x7f800000, neg=0x80000000, nan=0x7fc12345;
        auto pack=[](std::array<uint32_t,8> v) { return std::bit_cast<Lanes>(v); };
        // Only the upper half raises exceptions: invalid, precision, overflow and divide by zero.
        auto a=pack({one,neg|one,neg,one,0,one,0x7f7fffff,one});
        auto b=pack({two,inf,one,nan,0,0x40400000,half,neg});
        for (bool wide : {false,true}) {
            const auto width=wide ? 32u : 16u;
            const auto vex=uint8_t(wide ? 0xfc : 0xf8);
            const auto flags=wide ? 0x2du : 0u;
            const auto out=wide ? pack({half,neg,neg,nan,0xffc00000,0x3eaaaaab,inf,neg|inf})
                                : pack({half,neg,neg,nan});
            probe({0xc5,vex,0x5e,0xc1},a,b,scoped|2,out,flags);
            const std::vector<uint8_t> mem{0xc5,vex,0x5e,0x44,0x0a,108};
            probe(mem,a,b,scoped,out,flags,UINT64_MAX,3,{},width);
            probe(mem,a,b,scoped,a,0,UINT64_MAX,3,"read_unmapped",width,true);
            for (auto mode : {0x1d80,0x3f80})
                probe({0xc5,vex,0x5e,0xc1},a,b,mode,a,0,UINT64_MAX,0,"unsupported_packed_float_mxcsr");
        }
        const std::vector<uint8_t> reg{0xc5,0xf8,0x5e,0xc1};
        probe(reg,pack({0x80800000,3,one,nan}),pack({two,two,0xff812345,0xff812345}),0x1f80,
              pack({0x80400000,2,0xffc12345,nan}),0x33);
        probe(reg,pack({0x80800000,one,one,one}),pack({two,one,one,one}),0x9f80,
              pack({neg,one,one,one}),0x30);
        probe(reg,pack({one,neg|1,one,one}),pack({neg|1,one,one,one}),0x1fc0,
              pack({neg|inf,neg,one,one}),4);
        // Destination aliases the divisor in both operations.
        probe({0xc5,0xfd,0x6f,0xd8,  // vmovdqa ymm3, ymm0
               0xc5,0xfd,0x6f,0xd1,  // vmovdqa ymm2, ymm1
               0xc5,0xe4,0x5e,0xd2,  // vdivps ymm2, ymm3, ymm2
               0xc5,0xe0,0x5e,0xd2,  // vdivps xmm2, xmm3, xmm2
               0xc5,0xfd,0x6f,0xc2}, // vmovdqa ymm0, ymm2
              pack({one,two,neg|one,neg|two,one,one,one,one}),
              pack({two,half,neg|two,neg|half,one,two,half,one}),
              scoped,pack({two,half,neg|two,neg|half}),0);
    }

    void extrema_packed() {
        constexpr uint32_t one=0x3f800000, two=0x40000000, neg=0x80000000;
        constexpr uint32_t nan=0x7fc12345, snan=0xff812345, inf=0x7f800000;
        using Words=std::array<uint32_t,8>;
        auto pack=[](Words v) { return std::bit_cast<Lanes>(v); };
        const auto a=pack({neg|two,one,neg,0,nan,one,inf,neg|inf});
        const auto b=pack({neg|one,neg|two,0,neg,two,snan,neg|inf,one});
        for (bool wide : {false,true}) for (uint8_t op : {0x5d,0x5f}) {
            const auto vex=uint8_t(wide ? 0xfc : 0xf8);
            const unsigned width=wide ? 32 : 16;
            // Equal zeros and unordered pairs forward the second operand bit-for-bit.
            auto lanes=op==0x5d ? Words{neg|two,neg|two,0,neg,two,snan,neg|inf,neg|inf}
                                : Words{neg|one,one,0,neg,two,snan,inf,one};
            if (!wide) lanes[4]=lanes[5]=lanes[6]=lanes[7]=0;
            const auto expected=pack(lanes);
            const std::vector<uint8_t> reg{0xc5,vex,op,0xc1};
            const std::vector<uint8_t> mem{0xc5,vex,op,0x44,0x0a,108};
            probe(reg,a,b,scoped|4,expected,wide ? 1 : 0);
            probe(mem,a,b,scoped,expected,wide ? 1 : 0,UINT64_MAX,3,{},width);
            probe(mem,a,b,scoped,a,0,UINT64_MAX,3,"read_unmapped",width,true);
            for (auto mode : {0x1f00,0x3f80})
                probe(reg,a,b,mode,a,0,UINT64_MAX,0,"unsupported_packed_float_mxcsr");
            probe(reg,pack({nan,one}),pack({one,nan}),scoped,pack({one,nan}),1);
            // FTZ alone cannot flush a selected subnormal. DAZ preserves its sign.
            const auto sub=pack({1,neg|1});
            probe(reg,sub,sub,0x9f80,sub,2);
            probe(reg,sub,sub,scoped,pack({0,neg}),0);
        }
        probe({0xc5,0xfc,0x10,0x17,  // vmovups ymm2, [rdi]
               0xc5,0xec,0x5d,0xd1,  // vminps ymm2, ymm2, ymm1
               0xc5,0xec,0x5f,0xd1,  // vmaxps ymm2, ymm2, ymm1
               0xc5,0xfc,0x11,0x17,  // vmovups [rdi], ymm2
               0xc5,0xfc,0x10,0x07}, // vmovups ymm0, [rdi]
              a,b,scoped,b,1);
    }

    void merge_memory_halves() {
        // The m64 operand ends on a page boundary. A preceding scalar load
        // leaves a nonzero destination that must be replaced by XMM1's zero.
        constexpr uint64_t payload=0x1234567887654321ull;
        cpu.write(end-8-1784+148,std::bit_cast<std::array<uint8_t,4>>(1.75f));
        probe({
            0x4c,0x8d,0xb6,0x08,0xf9,0xff,0xff,        // lea r14,[rsi-1784]
            0xc5,0xf0,0x57,0xc9,                       // vxorps xmm1,xmm1,xmm1
            0xc4,0xc1,0x7a,0x10,0x86,0x94,0,0,0,      // vmovss xmm0,[r14+148]
            0xc4,0xc1,0x70,0x16,0x86,0xf8,0x06,0,0,   // vmovhps xmm0,xmm1,[r14+1784]
        },{1,2,3,4},{payload,5,6,7},scoped,{0,payload},0);

        constexpr Lanes src{0x7ff0000000000001,sign,3,4}, prior{payload,8,9,10};
        for (uint8_t prefix : {0,1}) for (uint8_t opcode : {0x12,0x16}) {
            // WIG=1, xmm1,xmm0,[rdx+rcx+108]. Spill all 256 bits to check upper clearing.
            std::vector<uint8_t> op{0xc4,0xe1,uint8_t(0xf8|prefix),opcode,0x4c,0x0a,108,
                                    0xc5,0xfd,0x6f,0xc1};
            const Lanes expected=opcode==0x16 ? Lanes{src[0],payload} : Lanes{payload,src[1]};
            probe(op,src,prior,scoped|4,expected,0,UINT64_MAX,3,{},8);
            probe(op,src,prior,scoped,src,0,UINT64_MAX,3,"read_unmapped",8);
        }
    }

    void shuffle_double() {
        constexpr Lanes a{0x7ff0000000000001,sign,3,4}, b{5,6,7,8};
        for (bool wide : {false,true}) {
            const auto width=wide ? 32u : 16u;
            const auto vex=uint8_t(wide ? 0xfd : 0xf9);
            for (uint8_t mask : {0x02,0xfd,0xf6,0x09}) {
                const Lanes expected{a[mask&1],b[(mask>>1)&1],
                    wide ? a[2+((mask>>2)&1)] : 0,wide ? b[2+((mask>>3)&1)] : 0};
                probe({0xc5,vex,0xc6,0xc1,mask},a,b,scoped,expected,0);
                probe({0xc4,0xe1,vex,0xc6,0x44,0x0a,108,mask},a,b,scoped,
                      expected,0,UINT64_MAX,3,{},width);
            }
            probe({0xc5,vex,0xc6,0x06,2},a,b,scoped,a,0,UINT64_MAX,3,"read_unmapped",width);
            // VPERMILPD immediate takes both qwords from one source.
            probe({0xc4,0xe3,uint8_t(vex&0x7f),0x05,0xc1,6},a,b,scoped,
                  {5,6,wide ? 8u : 0u,wide ? 7u : 0u},0);
        }

        using Values=std::array<float,8>;
        constexpr Values left{1,2,3,4,5,6,7,8}, right{9,10,11,12,13,14,15,16};
        constexpr uint8_t program[]{
            0xc5,0xfe,0x6f,0x1f,            // vmovdqu ymm3,[rdi]
            0xc5,0xfe,0x6f,0x57,32,         // vmovdqu ymm2,[rdi+32]
            0xc5,0xe5,0xc6,0xf2,2,          // vshufpd ymm6,ymm3,ymm2,2
            0xc5,0xc8,0xc6,0xf6,0x1b,       // vshufps xmm6,xmm6,xmm6,27
            0xc4,0xe3,0x49,0x0c,0xf2,5,     // vblendps xmm6,xmm6,xmm2,5
            0xc4,0xe2,0x7d,0x19,0xfe,       // vbroadcastsd ymm7,xmm6
            0xc4,0xe3,0x6d,0x18,0xd6,1,     // vinsertf128 ymm2,ymm2,xmm6,1
            0xc5,0xfb,0x12,0xf6,            // vmovddup xmm6,xmm6
            0xc4,0xe3,0x6d,0x0c,0xd6,0xaa,  // vblendps ymm2,ymm2,ymm6,170
            0xc4,0xe2,0x65,0xb8,0xd7,       // vfmadd231ps ymm2,ymm3,ymm7
            0xc5,0xfe,0x7f,0x17,            // vmovdqu [rdi],ymm2
            0xc4,0xe3,0xfd,0x01,0xc2,0x55,  // vpermpd ymm0,ymm2,85
            0xc5,0xfe,0x7f,0x47,32,0xcc,    // vmovdqu [rdi+32],ymm0; int3
        };
        const auto pc=next;
        next+=128;
        cpu.write(pc,program);
        cpu.write(data,std::bit_cast<Bytes>(left));
        cpu.write(data+32,std::bit_cast<Bytes>(right));
        const auto id=cpu.create({.rip=pc,.rdi=data});
        const auto result=cpu.run(id,24,std::chrono::steady_clock::now()+3s);
        Bytes sum{}, permuted{};
        cpu.read(data,sum);
        cpu.read(data+32,permuted);
        if (result.reason!=Reason::service || result.trap_pc!=pc+sizeof(program)-1 ||
            std::bit_cast<Values>(sum)!=Values{18,33,38,55,54,66,74,88} ||
            std::bit_cast<Values>(permuted)!=Values{38,55,38,55,38,55,38,55})
            throw std::runtime_error("VSHUFPD through packed blend, FMA and permutation");
    }

    void duplicate_lanes() {
        using Words=std::array<uint32_t,8>;
        constexpr Words words{0x7f800001,0x80000000,3,4,0xff800001,6,7,8};
        constexpr auto source=std::bit_cast<Lanes>(words);
        constexpr Lanes prior{11,12,13,14};
        struct Dup { uint8_t pp, op; Words result; };
        constexpr Dup forms[]{
            {3,0x12,{words[0],words[1],words[0],words[1],words[4],6,words[4],6}},
            {2,0x12,{words[0],words[0],3,3,words[4],words[4],7,7}},
            {2,0x16,{words[1],words[1],4,4,6,6,8,8}},
        };
        for (bool wide : {false,true}) for (const auto& form : forms) {
            const auto vex=uint8_t((wide ? 0xfc : 0xf8)|form.pp);
            const unsigned width=wide ? 32 : form.pp==3 ? 8 : 16;
            auto expected=std::bit_cast<Lanes>(form.result);
            if (!wide) expected[2]=expected[3]=0;
            probe({0xc5,vex,form.op,0xc0},source,prior,scoped|4,expected,0);
            const std::vector<uint8_t> mem{0xc4,0xe1,vex,form.op,0x44,0x0a,108};
            probe(mem,prior,source,scoped|4,expected,0,UINT64_MAX,3,{},width);
            probe(mem,prior,source,scoped,prior,0,UINT64_MAX,3,"read_unmapped",width,!wide);
            probe({0xc5,uint8_t(vex^8),form.op,0xc1},prior,source,scoped,prior,0,
                  UINT64_MAX,0,"invalid_instruction");
        }
        probe({0xc5,0xfe,0x6f,0xe1,   // vmovdqu ymm4,ymm1
               0xc5,0x7f,0x12,0xc4,   // vmovddup ymm8,ymm4
               0xc5,0x7e,0x7f,0xc0},  // vmovdqu ymm0,ymm8
              prior,source,scoped,std::bit_cast<Lanes>(forms[0].result),0);
    }

    void divide_single() {
        using Words = std::array<uint32_t,8>;
        auto lanes = [](uint32_t x) {
            return std::bit_cast<Lanes>(Words{x,0xff800011,12,13,14,15,16,17});
        };
        auto result = [](uint32_t x) {
            return std::bit_cast<Lanes>(Words{x,0xff800011,12,13});
        };
        constexpr uint32_t one = 0x3f800000, two = 0x40000000;
        // The high divisor aliases the destination. Merge the first source's
        // remaining XMM lanes and clear the upper half of YMM8.
        probe({0xc5,0x7e,0x6f,0x47,32,
               0xc4,0x41,0x7a,0x5e,0xc0,
               0xc5,0x7e,0x7f,7,0xc5,0xfe,0x6f,7},
              lanes(one),{two,33,44,55},scoped | 4,result(0x3f000000),0);
        // Sticky precision admits ordinary values to the native FEX guard.
        probe({0xc4,0xe1,0x7a,0x5e,0xc9,0xc5,0xfe,0x6f,0xc1},
              lanes(one),{two,33,44,55},0x1fa0,result(0x3f000000),0);
        for (const auto& mem : {std::vector<uint8_t>{0xc4,0xe1,0x7a,0x5e,0x44,0x0a,108},
                                std::vector<uint8_t>{0xc5,0xfa,0x5e,6}}) {
            probe(mem,lanes(one),{two},0x1fa0,result(0x3f000000),0,UINT64_MAX,3,{},4);
            probe(mem,lanes(one),{0},0x1fa0,result(0x7f800000),4,UINT64_MAX,3,{},4);
            probe(mem,lanes(one),{0x40400000},0x1f84,result(0x3eaaaaab),0x20,UINT64_MAX,3,{},4);
            probe(mem,lanes(one),{0xff812345},scoped,result(0xffc12345),1,UINT64_MAX,3,{},4);
            probe(mem,lanes(one),{0x80000001},0x1fc0,result(0xff800000),4,UINT64_MAX,3,{},4);
            probe(mem,lanes(0x80800000),{two},0x9f80,result(0x80000000),0x30,UINT64_MAX,3,{},4);
            probe(mem,lanes(one),{two},0x3f80,lanes(one),0,UINT64_MAX,3,"unsupported_vdivss",4);
            probe(mem,lanes(one),{two},scoped,lanes(one),0,UINT64_MAX,3,"read_unmapped",4);
        }
    }

    void blend_bytes() {
        Bytes a{}, b{};
        for (unsigned i = 0; i < 32; ++i) {
            a[i] = uint8_t(i * 53);
            b[i] = uint8_t(255 - i);
        }
        const auto left = std::bit_cast<Lanes>(a), right = std::bit_cast<Lanes>(b);
        for (bool wide : {true,false}) {
            const uint8_t vex = wide ? 0x7d : 0x79;
            const unsigned width = wide ? 32 : 16;
            Bytes bytes{};
            for (unsigned i = 0; i < width; ++i) bytes[i] = a[i] & 128 ? b[i] : a[i];
            const auto expected = std::bit_cast<Lanes>(bytes);
            // Mask aliases destination and first input. Ignore the low immediate nibble.
            probe({0xc4,0xe3,vex,0x4c,0xc1,0x0f},left,right,scoped | 4,expected,0);
            const std::vector<uint8_t> mem{0xc4,0xe3,vex,0x4c,0x44,0x0a,108,0x03};
            probe(mem,left,right,scoped,expected,0,UINT64_MAX,3,{},width);
            // Even an all-clear mask must read the complete memory operand.
            probe(mem,{},right,scoped,{},0,UINT64_MAX,3,"read_unmapped",width);
        }
    }

    void unpack_qwords() {
        // PD and QDQ copy raw qwords even with DAZ/FTZ and signaling NaNs.
        const Lanes a{0x7ff0000000000042, sign | 2, sign | 1, 4};
        const Lanes b{sign, 0x7ff0000000000001, 0xfff0000000001234, 8};
        for (uint8_t op : {0x14, 0x15, 0x6c, 0x6d}) {
            const unsigned half = op & 1;
            for (bool wide : {true, false}) {
                const unsigned width = wide ? 32 : 16;
                const uint8_t vex = wide ? 0xfd : 0xf9;
                Lanes expected{a[half], b[half]};
                if (wide) {
                    expected[2] = a[half + 2];
                    expected[3] = b[half + 2];
                }
                // High first source and aliased second source. Read back all 256 bits.
                probe({0xc5,0x7e,0x6f,0x27, // vmovdqu ymm12, [rdi]
                       0xc5,uint8_t(vex ^ 0x60),op,0xc9,
                       0xc5,0xfe,0x6f,0xc1}, a,b,scoped | 4,expected,0);
                probe({0xc5,vex,op,0xc1}, a,b,0x1f80,expected,0);
                // VEX3 with a high RHS and a distinct destination.
                probe({0xc5,0x7e,0x6f,0x47,32, // vmovdqu ymm8, [rdi+32]
                       0xc4,0xc1,uint8_t(vex & 0x7f),op,0xd0,
                       0xc5,0xfe,0x6f,0xc2}, a,b,scoped,expected,0);
                // WIG, indexed m128/m256 ending exactly at or across the page boundary.
                const std::vector<uint8_t> mem{0xc4,0xe1,vex,op,0x44,0x0a,108};
                probe(mem,a,b,scoped,expected,0,UINT64_MAX,3,{},width);
                probe(mem,a,b,scoped,a,0,UINT64_MAX,3,"read_unmapped",width);
            }
        }
    }

    void unpack_high() {
        using Words = std::array<uint32_t,8>;
        const auto a = std::bit_cast<Lanes>(Words{1,2,3,4,5,6,7,8});
        const auto b = std::bit_cast<Lanes>(Words{9,10,0xff800011,12,13,14,15,16});
        for (bool wide : {false,true}) {
            const uint8_t vex = wide ? 0x7c : 0x78;
            const unsigned width = wide ? 32 : 16;
            const auto expected = std::bit_cast<Lanes>(wide ?
                Words{3,0xff800011,4,12,7,15,8,16} : Words{3,0xff800011,4,12});
            // Seed the destination's upper lanes, then copy the entire result back.
            probe({0xc5,0x7e,0x6f,0x5f,32,  // vmovdqu ymm11, [rdi+32]
                   0xc5,0xfe,0x6f,0x3f,     // vmovdqu ymm7, [rdi]
                   0xc4,uint8_t(wide ? 0x41 : 0xc1),vex,0x15,uint8_t(wide ? 0xd3 : 0xfb),
                   0xc5,uint8_t(wide ? 0x7e : 0xfe),0x7f,uint8_t(wide ? 0x17 : 0x3f), // vmovdqu [rdi], ymm10/7
                   0xc5,0xfe,0x6f,7}, a,b,scoped,expected,0);
            const std::vector<uint8_t> mem{0xc5,uint8_t(vex | 0x80),0x15,6};
            probe(mem,a,b,scoped,expected,0,UINT64_MAX,3,{},width);
            probe(mem,a,b,scoped,a,0,UINT64_MAX,3,"read_unmapped",width);
        }
    }

    void reciprocal_sqrt() {
        using Words = std::array<uint32_t,8>;
        const auto a = std::bit_cast<Lanes>(Words{0,0x80000000,1,0x807fffff,
                                                  0x7f800000,0xbf800000,0xff801234,0x7fc05678});
        for (bool wide : {false,true}) {
            const unsigned width = wide ? 32 : 16;
            const uint8_t vex = wide ? 0xfc : 0xf8;
            Words special{0x7f800000,0xff800000,0x7f800000,0xff800000};
            if (wide) special = {special[0],special[1],special[2],special[3],
                                  0,0xffc00000,0xffc01234,0x7fc05678};
            const auto expected = std::bit_cast<Lanes>(special);
            probe({0xc5,vex,0x52,0xc0},a,{},0x1f80,expected,0);
            const std::vector<uint8_t> mem{0xc5,vex,0x52,6};
            probe(mem,a,a,scoped|4,expected,0,UINT64_MAX,3,{},width,true);
            probe(mem,a,a,scoped,a,0,UINT64_MAX,3,"read_unmapped",width,true);
        }
        const std::array<float,8> input{1,2,3,4,0x1p-126f,0x1.fffffep127f,0.125f,33};
        const uint8_t program[]{
            0xc5,0xfe,0x6f,0x17,  // vmovdqu ymm2, [rdi]
            0xc5,0xfc,0x52,0xda,  // vrsqrtps ymm3, ymm2
            0xc5,0xfe,0x7f,0x1f,0xcc};
        cpu.write(next,program);
        cpu.write(data,std::bit_cast<Bytes>(input));
        auto id = cpu.create({.rip = next, .rdi = data});
        next += 64;
        if (cpu.run(id,8,std::chrono::steady_clock::now()+3s).reason != Reason::service)
            throw std::runtime_error("VRSQRTPS execution");
        Bytes output{};
        cpu.read(data,output);
        const auto approx = std::bit_cast<decltype(input)>(output);
        for (unsigned i = 0; i < input.size(); ++i)
            if (!(std::abs(approx[i]*std::sqrt(double(input[i]))-1) <= 1.5*0x1p-12))
                throw std::runtime_error("VRSQRTPS relative error");
    }

    void truncate() {
        const std::vector<uint8_t> reg32{0xc5,0xfb,0x2c,0xc0}, mem32{0xc5,0xfb,0x2c,0x06};
        const std::vector<uint8_t> reg64{0xc4,0xe1,0xfb,0x2c,0xc0}, mem64{0xc4,0xe1,0xfb,0x2c,0x06};
        for (unsigned mode : {0x1f80,0x3f80,0x5f80,0x7f80}) {
            const Lanes source{bits(-2.75),11,12,13};
            probe(reg32, source, {}, mode, source, 0x20, 0xfffffffe);
            probe(mem64, {}, source, mode, {}, 0x20, UINT64_MAX-1);
        }
        probe(mem32, {}, {bits(0x1p31)}, 0x1f80, {}, 1, 0x80000000);
        probe(mem64, {}, {bits(0x1p63)}, 0x1fa0, {}, 1, sign);
        probe(reg32, {bits(3)}, {}, 0x1f80, {bits(3)}, 0, 3);
        probe(mem32, {}, {bits(0x1p31)}, scoped, {}, 1, 0x80000000);
        probe(mem32, {}, {bits(-0x1p31)}, scoped, {}, 0, 0x80000000);
        probe(mem64, {}, {bits(-0x1p63)}, scoped, {}, 0, sign);
        probe(mem64, {}, {bits(0x1p63)}, scoped, {}, 1, sign);
        probe(reg64, {0x7ff8000000000001}, {}, scoped, {0x7ff8000000000001}, 1, sign);
        probe(reg64, {sign|1}, {}, scoped, {sign|1}, 0, 0);
        probe(mem32, {}, {1}, 0x1f80, {}, 0x20, 0);
        probe(mem64, {}, {}, scoped, {}, 0, UINT64_MAX, 0, "read_unmapped");
        probe(mem32, {}, {bits(3.5)}, 0x0f80, {}, 0, UINT64_MAX, 0, "unsupported_double_mxcsr");
    }
};
}

int main(int argc, char** argv) try {
    auto make_cpu = [&] {
        auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
        cpu->map(code, data-code, 5);
        cpu->map(data, 4096, 6);
        return cpu;
    };
    {
        auto strict = make_cpu();
        Cases defaults{*strict};
        defaults.probe({0xc5,0xec,0x5d,0xd1},{},{},0x1f80,{},0,
                       UINT64_MAX,0,"invalid_instruction");
        for (uint8_t selector : {3,5})
            defaults.probe({0xc5,0xfc,0xc2,0xc1,selector},{},{},0x1f80,{},0,
                           UINT64_MAX,0,"unsupported_packed_float");
    }
    auto cpu = make_cpu();
    enable_scoped_vdivss(*cpu);
    Cases cases{*cpu};
    cases.blend_bytes();
    cases.divide_single();
    cases.arithmetic();
    cases.truncate();
    cases.widen();
    cases.round_packed();
    cases.fused_double();
    cases.compare_packed();
    cases.blend_double();
    cases.divide_packed();
    cases.extrema_packed();
    cases.merge_memory_halves();
    cases.shuffle_double();
    cases.duplicate_lanes();
    cases.unpack_qwords();
    cases.unpack_high();
    cases.reciprocal_sqrt();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
