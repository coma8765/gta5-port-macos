#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Bytes = std::array<uint8_t, 32>;
enum class Source { reg, memory, crossing };

void probe(Engine& cpu, uint64_t pc, bool wide, Source form, uint8_t opcode,
           Bytes left, Bytes rhs, Bytes expected) {
    const unsigned width = wide ? 32 : 16;
    const bool fault = form == Source::crossing;
    const auto address = end - width + fault;
    const uint8_t map = opcode == 0x29 ? 2 : 1;
    std::vector<uint8_t> bytes{
        0xc5, 0xfe, 0x6f, 7,          // vmovdqu ymm0, [rdi]
        0xc5, 0xfe, 0x6f, 0x4f, 32,   // vmovdqu ymm1, [rdi+32]
    };
    const uint8_t vex = wide ? 0xfd : 0xf9;
    if (form == Source::reg) {
        if (map == 2)
            bytes.insert(bytes.end(), {0xc4, 0xe2, uint8_t(vex & 0x7f), opcode, 0xc1});
        else
            bytes.insert(bytes.end(), {0xc5, vex, opcode, 0xc1}); // v0, v0, v1
    } else {
        // WIG=1, v0, v0, [r8+r9*2-8]. Read exactly one vector.
        bytes.insert(bytes.end(), {0xc4, uint8_t(0x80 | map), vex, opcode, 0x44, 0x48, 0xf8});
    }
    bytes.insert(bytes.end(), {0xc5, 0xfe, 0x7f, 7, 0xcc});
    cpu.write(pc, bytes);
    cpu.write(data, left);
    cpu.write(data + 32, rhs);
    cpu.write(address, {rhs.data(), width - fault});
    const auto id = cpu.create({.rip = pc, .rdi = data, .r8 = address, .r9 = 4});
    const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
    Bytes output{};
    cpu.read(data, output);
    if (fault) {
        if (result.reason == Reason::fault && result.detail == "read_unmapped" &&
            result.state.rip == pc + 9 && result.fault_address == address) return;
    } else if (result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1 &&
               output == expected) return;
    std::fprintf(stderr, "opcode=%x width=%u source=%d %s rip=%llx\n",
                 opcode, width, int(form), result.detail.c_str(), result.state.rip);
    throw std::runtime_error("packed integer result or fault");
}

template<class T>
void probe(Engine& cpu, uint64_t pc, bool wide, Source form, uint8_t opcode, bool add) {
    const unsigned width = wide ? 32 : 16;
    std::array<T, 32 / sizeof(T)> left{}, right{}, expected{};
    for (unsigned i = 0; i < left.size(); ++i) {
        // Alternate underflow and overflow. Distinct offsets expose cross-lane carries.
        left[i] = (i & 1) ? std::numeric_limits<T>::max() : 0;
        right[i] = T(1 + i * 5);
        if (i < width / sizeof(T))
            expected[i] = add ? T(left[i] + right[i]) : T(left[i] - right[i]);
    }
    probe(cpu, pc, wide, form, opcode, std::bit_cast<Bytes>(left),
          std::bit_cast<Bytes>(right), std::bit_cast<Bytes>(expected));
}

void compare(Engine& cpu, uint64_t pc, bool wide, Source form) {
    using Dwords = std::array<uint32_t, 8>;
    using Words = std::array<int16_t, 16>;
    constexpr uint32_t all = UINT32_MAX;
    // Mismatches in only the high or only the low dword must clear the entire qword.
    const auto lhs = std::bit_cast<Bytes>(Dwords{1,2,3,4,5,6,all,8});
    const auto rhs = std::bit_cast<Bytes>(Dwords{1,2,3,9,0,6,all,8});
    Dwords eq64{all,all,0,0,0,0,all,all}, eq32{all,all,all,0,0,all,all,all};
    const Words a{-32768,32767,-1,0,1,2,-4,-2,8,9,10,11,12,13,14,15};
    const Words b{32767,-32768,0,-1,1,3,-5,-2,8,7,9,12,11,13,15,14};
    Words gt{0,-1,0,-1,0,0,-1,0,0,-1,-1,0,-1,0,0,-1};
    if (!wide) {
        for (unsigned i = 4; i < 8; ++i) eq64[i] = eq32[i] = 0;
        for (unsigned i = 8; i < 16; ++i) gt[i] = 0;
    }
    probe(cpu, pc, wide, form, 0x29, lhs, rhs, std::bit_cast<Bytes>(eq64));
    probe(cpu, pc + 48, wide, form, 0x76, lhs, rhs, std::bit_cast<Bytes>(eq32));
    probe(cpu, pc + 96, wide, form, 0x65, std::bit_cast<Bytes>(a), std::bit_cast<Bytes>(b),
          std::bit_cast<Bytes>(gt));
}

void pack_mask(Engine& cpu) {
    using Dwords = std::array<int32_t, 8>;
    constexpr uint8_t program[]{
        0xc5, 0xfe, 0x6f, 0x17,       // vmovdqu ymm2, [rdi]
        0xc4, 0xe2, 0x6d, 0x29, 0xda, // vpcmpeqq ymm3, ymm2, ymm2
        0xc5, 0xe5, 0x6b, 0xda,       // vpackssdw ymm3, ymm3, ymm2
        0xc5, 0xe5, 0x76, 0xda,       // vpcmpeqd ymm3, ymm3, ymm2
        0xc5, 0xfe, 0x7f, 0x1f, 0xcc, // vmovdqu [rdi], ymm3
    };
    cpu.write(code, program);
    cpu.write(data, std::bit_cast<Bytes>(Dwords{0,0,-1,-1,-1,-1,0,0}));
    auto id = cpu.create({.rip = code, .rdi = data});
    const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
    Bytes output{};
    cpu.read(data, output);
    if (result.reason != Reason::service ||
        std::bit_cast<Dwords>(output) != Dwords{0,0,0,-1,-1,-1,0,-1})
        throw std::runtime_error("VPCMPEQQ mask through VPACKSSDW and VPCMPEQD");
}
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    pack_mask(*cpu);
    auto pc = code + 64;
    for (bool wide : {true, false}) {
        for (auto form : {Source::reg, Source::memory, Source::crossing}) {
            compare(*cpu, pc, wide, form);
            pc += 144;
            for (bool add : {false, true}) {
                probe<uint16_t>(*cpu, pc, wide, form, add ? 0xfd : 0xf9, add);
                probe<uint8_t>(*cpu, pc + 64, wide, form, add ? 0xfc : 0xf8, add);
                probe<uint32_t>(*cpu, pc + 128, wide, form, add ? 0xfe : 0xfa, add);
                probe<uint64_t>(*cpu, pc + 192, wide, form, add ? 0xd4 : 0xfb, add);
                pc += 256;
            }
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
