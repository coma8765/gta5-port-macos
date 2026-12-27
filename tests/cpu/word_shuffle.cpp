#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Bytes = std::array<uint8_t, 32>;
using Words = std::array<int16_t, 16>;
using Dwords = std::array<int32_t, 8>;

struct Cases {
    Engine& cpu;
    uint64_t next = code;

    void probe(std::vector<uint8_t> instruction, Bytes seed, Bytes input, Bytes expected,
               unsigned width, bool crossing = false, bool invalid = false, uint64_t eax = 0) {
        const auto pc = next;
        next += 64;
        const auto source = end - width + crossing;
        std::vector<uint8_t> bytes{0xc5, 0xfe, 0x6f, 0x07}; // vmovdqu ymm0, [rdi]
        bytes.insert(bytes.end(), instruction.begin(), instruction.end());
        bytes.insert(bytes.end(), {0xc5, 0xfe, 0x7f, 0x07, 0xcc});
        cpu.write(pc, bytes);
        cpu.write(data, seed);
        if (!crossing) cpu.write(source, {input.data(), width});
        auto id = cpu.create({.rip = pc, .rdi = data, .rsi = source, .r8 = source, .r9 = 4});
        auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
        if (invalid || crossing) {
            if (result.reason != Reason::fault || result.state.rip != pc + 4 ||
                result.detail != (invalid ? "invalid_instruction" : "read_unmapped") ||
                (crossing && result.fault_address != source))
                throw std::runtime_error("word shuffle/pack fault");
            return;
        }
        Bytes actual{};
        cpu.read(data, actual);
        if (result.reason != Reason::service || result.trap_pc != pc + bytes.size() - 1 ||
            actual != expected || result.state.rax != eax)
            throw std::runtime_error("word shuffle/pack lanes or width");
    }

    void mixed() {
        // Reversing the upper four words of each lane shifts its final two
        // positive dwords above INT16_MAX. Check saturation after extracting.
        probe({
            0xc5, 0xfe, 0x70, 0xc0, 0x1b,       // vpshufhw ymm0, ymm0, 0x1b
            0xc4, 0xe3, 0x7d, 0x39, 0xc1, 1,    // vextracti128 xmm1, ymm0, 1
            0xc5, 0xf1, 0xef, 0xc8,             // vpxor xmm1, xmm1, xmm0
            0xc5, 0xf9, 0x6b, 0xc1,             // vpackssdw xmm0, xmm0, xmm1
            0xc4, 0xe3, 0x79, 0x14, 0xc0, 14,   // vpextrb eax, xmm0, 14
        }, std::bit_cast<Bytes>(Dwords{1,2,3,4,5,6,7,8}), {},
           std::bit_cast<Bytes>(Words{1,2,32767,32767,4,4,32767,32767}), 32, false, false, 255);
    }

    void shuffle(bool wide, bool high) {
        const unsigned width = wide ? 32 : 16;
        const uint8_t vex = (wide ? 0xfc : 0xf8) | (high ? 2 : 3);
        const Words input{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
        Words expected = high ? Words{1,2,3,4,8,7,6,5,9,10,11,12,16,15,14,13}
                              : Words{4,3,2,1,5,6,7,8,12,11,10,9,13,14,15,16};
        if (!wide) for (unsigned i = 8; i < 16; ++i) expected[i] = 0;
        const auto src = std::bit_cast<Bytes>(input), dst = std::bit_cast<Bytes>(expected);
        probe({0xc5, vex, 0x70, 0xc0, 0x1b}, src, {}, dst, width); // in place
        for (bool fault : {false, true}) {
            // WIG=1, [r8+r9*2-8]. Source ends at a guard page.
            probe({0xc4, 0x81, vex, 0x70, 0x44, 0x48, 0xf8, 0x1b},
                  {}, src, dst, width, fault);
        }
        probe({0xc5, uint8_t(vex ^ 8), 0x70, 0xc0, 0x1b}, {}, {}, {}, width, false, true);
    }

    void blend(bool wide) {
        const unsigned width = wide ? 32 : 16;
        const uint8_t vex = wide ? 0x7d : 0x79;
        const Words left{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
        const Words right{-1,-2,-3,-4,-5,-6,-7,-8,-9,-10,-11,-12,-13,-14,-15,-16};
        const auto a = std::bit_cast<Bytes>(left), b = std::bit_cast<Bytes>(right);
        for (uint8_t mask : {0xaa, 0x81, 0x42, 0, 255}) {
            Words expected{};
            for (unsigned i = 0; i < width/2; ++i)
                expected[i] = mask & (1u << (i%8)) ? right[i] : left[i];
            const auto result = std::bit_cast<Bytes>(expected);
            // Destination aliases the first operand. Source ends at a guard page.
            probe({0x48,0x8d,0x9e,0,0xff,0xff,0xff,  // lea rbx, [rsi-256]
                   0xc4,0xe3,vex,0x0e,0x83,0,1,0,0,mask}, a,b,result,width);
            // Alias the second operand instead, with WIG=1.
            probe({0xc5,0xfe,0x6f,0x0e,  // vmovdqu ymm1, [rsi]
                   0xc4,0xe3,uint8_t(vex ^ 0x88),0x0e,0xc0,mask}, b,a,result,32);
            // Even an all-zero mask must read the full vector.
            probe({0xc4,0x83,uint8_t(vex | 0x80),0x0e,0x44,0x48,0xf8,mask}, a,b,{},width,true);
        }
        if (wide) {
            const Words result{-2,2,-4,4,-6,6,-8,8,-10,10,-12,12,-14,14,-16,16};
            probe({0xc5,0xfe,0x6f,0x0e,             // vmovdqu ymm1, [rsi]
                   0xc5,0xf5,0x72,0xd1,0x10,        // vpsrld ymm1, ymm1, 16
                   0xc4,0xe3,0x75,0x0e,0xc8,0xaa,   // vpblendw ymm1, ymm1, ymm0, 0xaa
                   0xc4,0xe3,0x7d,0x0e,0xc1,0x55},  // vpblendw ymm0, ymm0, ymm1, 0x55
                  a,b,std::bit_cast<Bytes>(result),32);
        }
    }

    void pack(bool wide) {
        const uint8_t vex = wide ? 0xfd : 0xf9;
        const Dwords left{1,-2,32768,-32769,5,6,7,8}, right{-9,10,11,12,13,-14,-15,16};
        Words half{1,-2,32767,-32768,-9,10,11,12,5,6,7,8,13,-14,-15,16};
        const Words other{-128,128,0,1,2,3,4,5,6,7,8,9,10,11,12,13};
        Bytes bytes{1,254,127,128,247,10,11,12,128,127,0,1,2,3,4,5,
                    5,6,7,8,13,242,241,16,6,7,8,9,10,11,12,13};
        const auto seed = std::bit_cast<Bytes>(half);
        if (!wide) {
            for (unsigned i = 8; i < 16; ++i) half[i] = 0;
            for (unsigned i = 16; i < 32; ++i) bytes[i] = 0;
        }
        for (bool fault : {false, true}) {
            probe({0xc5, vex, 0x6b, 0x06}, std::bit_cast<Bytes>(left), std::bit_cast<Bytes>(right),
                  std::bit_cast<Bytes>(half), wide ? 32 : 16, fault);
            probe({0xc5, vex, 0x63, 0x06}, seed, std::bit_cast<Bytes>(other), bytes, wide ? 32 : 16, fault);
        }
    }
};
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    Cases cases{*cpu};
    cases.mixed();
    for (bool wide : {false, true}) {
        cases.shuffle(wide, false);
        cases.shuffle(wide, true);
        cases.pack(wide);
        cases.blend(wide);
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
