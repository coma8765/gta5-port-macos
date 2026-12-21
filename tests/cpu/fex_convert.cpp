#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Vector = std::array<uint64_t, 4>;
using State = std::array<Vector, 4>;
using Bytes = std::array<uint8_t, sizeof(State)>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rax,
                    r.rdi, r.rsi, r.rdx, r.rcx, r.r8, r.r9);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    uint64_t pc = code;
    auto probe = [&](bool to_float, bool wide, bool memory, uint64_t input, uint64_t expected,
                     uint32_t mode = 0x1f84, uint64_t address = data + 257, bool high = false) {
        // Keep distinct destination and VEX.vvvv lanes. The reference SSE
        // helper ignores vvvv and leaves all 224 upper destination bits live.
        State initial{{{0x1234567800000000,11,12,13}, {21,22,23,24},
                       {0xdeadbeef00000000ULL | uint32_t(input),31,32,33}, {mode}}};
        const uint8_t prefix = high ? 0x7e : 0xfe;
        std::vector<uint8_t> program{
            0x0f,0xae,0x57,0x60,       // ldmxcsr [rdi+96]
            0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,0x20,
            0xc5,prefix,0x6f,0x57,0x40,
        };
        const auto entry = pc + program.size();
        program.insert(program.end(), {0x83,0xc0,1}); // set CF, PF, AF, ZF
        const auto conversion = pc + program.size();
        if (high) {
            // C4 W=0/1, xmm8,xmm9,r9d/r9 or r8d/r8,xmm10.
            // In memory forms r8 is both the base and the integer result.
            program.insert(program.end(), {0xc4, uint8_t(memory ? 0x01 : 0x41),
                uint8_t((wide ? 0x80 : 0) | (to_float ? 0x32 : 0x7a)),
                uint8_t(to_float ? 0x2a : 0x2c)});
            if (memory) program.insert(program.end(), {0x44,0x88,0xfd}); // [r8+r9*4-3]
            else program.push_back(to_float ? 0xc1 : 0xc2);
        } else {
            // xmm0,xmm1,edx/rdx or ecx/rcx,xmm2. Memory uses [rsi].
            if (wide) program.insert(program.end(), {0xc4,0xe1});
            else program.push_back(0xc5);
            program.push_back(to_float ? 0xf2 : 0xfa);
            program.push_back(to_float ? 0x2a : 0x2c);
            program.push_back((memory ? 0x06 : 0xc2) | (to_float ? 0 : 8));
        }
        const auto trap = pc + program.size();
        program.insert(program.end(), {
            0xcc,0x9f,                 // int3, lahf
            0xc5,prefix,0x7f,0x07,
            0xc5,prefix,0x7f,0x4f,0x20,
            0xc5,prefix,0x7f,0x57,0x40,
            0x0f,0xae,0x5f,0x60,0xcc,  // stmxcsr, int3
        });
        const unsigned width = to_float && wide ? 8 : 4;
        const bool fault = memory && address + width > end;
        const Registers regs{.rip=pc, .rax=0xffffffff, .rdi=data, .rsi=high ? 0 : address,
                             .rdx=high ? 0 : input, .rcx=0xabcdef1234567890,
                             .r8=address - 17, .r9=memory ? 5 : input};
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, program);
            cpu->write(data, std::bit_cast<Bytes>(initial));
            if (memory && !fault) {
                auto bytes = std::bit_cast<std::array<uint8_t,8>>(input);
                cpu->write(address, std::span(bytes).first(width));
            }
        }
        auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&](unsigned budget) {
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto x = ref->run(a, budget, deadline), y = trial->run(b, budget, deadline);
            if (state(x) != state(y)) throw std::runtime_error("conversion exit mismatch");
            return x;
        };
        auto setup = compare(4);
        if (setup.reason != Reason::budget || setup.state.rip != entry)
            throw std::runtime_error("conversion setup");
        std::fprintf(stderr, "CONVERT_CASE %u %s %u %s %s\n", seq,
                     to_float ? "VCVTSI2SS" : "VCVTTSS2SI", wide ? 64u : 32u,
                     high ? (memory ? "sib" : "high") : (memory ? "mem" : "reg"),
                     fault ? "fault" : (mode & ~63u) == 0x1f80 ? "native" : "mode");
        trial->profile_frame(seq++);
        auto result = compare(512);
        trial->profile_frame(seq++);
        if (fault) {
            if (result.reason != Reason::fault || result.state.rip != conversion ||
                result.state.rax || result.state.rcx != regs.rcx || result.state.r8 != regs.r8 ||
                result.state.r9 != regs.r9 || result.fault_address != end)
                throw std::runtime_error("conversion refund");
        } else {
            if (result.reason != Reason::service || result.state.rip != trap + 1 ||
                result.trap_pc != trap || result.state.rcx != (to_float || high ? regs.rcx : expected) ||
                result.state.r8 != (to_float || !high ? regs.r8 : expected) || result.state.r9 != regs.r9)
                throw std::runtime_error("conversion result");
            auto saved = compare(512);
            if (saved.reason != Reason::service || saved.state.rip != pc + program.size() ||
                saved.state.rax != 0x5700) throw std::runtime_error("conversion flags");
            if (to_float) initial[0][0] |= expected;
            for (auto* cpu : {ref.get(), trial.get()}) {
                Bytes output{};
                cpu->read(data, output);
                if (output != std::bit_cast<Bytes>(initial))
                    throw std::runtime_error("conversion YMM lanes or MXCSR");
            }
        }
        pc += program.size();
    };

    for (bool memory : {false, true}) {
        probe(true, false, memory, 0xffffffff01000001, 0x4b800000); // halfway
        probe(true, false, memory, 0x80000000, 0xcf000000, 0x1fbf);
        probe(true, true, memory, 0x8000000000000000, 0xdf000000);
        probe(true, true, memory, 0x7fffffffffffffff, 0x5f000000);
        probe(false, false, memory, 0xc0700000, 0xfffffffd);
        probe(false, true, memory, 0xc0700000, 0xfffffffffffffffd);
        probe(false, true, memory, 0x4f800000, 0x100000000);
        for (bool wide : {false, true}) {
            const uint64_t indefinite = wide ? 0x8000000000000000ULL : 0x80000000ULL;
            for (auto bits : {0x7f800000u, 0xff812345u, 0x7fc12345u, 0x7f7fffffu, 0xff7fffffu})
                probe(false, wide, memory, bits, indefinite);
            probe(false, wide, memory, 1, 0);
            probe(false, wide, memory, 0x80000000, 0, 0x1fa0);
        }
    }
    probe(true, false, false, 0x01000001, 0x4b800001, 0x5f80); // upward
    probe(false, true, true, 0x3fc00000, 1, 0x9f80);          // FTZ
    for (bool wide : {false, true}) {
        for (bool memory : {false, true}) {
            probe(true, wide, memory, 0xffffffff01000001, wide ? 0xcf7f0000 : 0x4b800000,
                  0x1f80, data + 257, true);
            probe(false, wide, memory, 0xc0700000, wide ? 0xfffffffffffffffd : 0xfffffffd,
                  0x1f80, data + 257, true);
        }
        probe(false, wide, true, 0, 0, 0x1f80, end - 3, true);
        for (bool to_float : {false, true}) {
            const unsigned width = to_float && wide ? 8 : 4;
            probe(to_float, wide, true, 0x3f800000, to_float ? 0x4e7e0000 : 1, 0x1f80, end - width);
            probe(to_float, wide, true, 0, 0, 0x1f80, end - width + 1);
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
