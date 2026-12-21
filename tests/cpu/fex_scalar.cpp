#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096;
using Vector = std::array<uint64_t, 4>;
using State = std::array<Vector, 4>;
using Bytes = std::array<uint8_t, sizeof(State)>;

void differential() {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    uint64_t pc = code;
    auto probe = [&](unsigned frame, const char* name, uint8_t opcode, bool wide,
                     uint64_t dst, uint64_t lhs, uint64_t rhs, uint32_t mode = 0x1fa4,
                     uint8_t modrm = 0xc2, bool destructive = false) {
        std::vector<uint8_t> program{
            0x0f,0xae,0x57,0x60,       // ldmxcsr [rdi+96]
            0x83,0xc0,1,               // add eax,1 sets CF, PF, AF and ZF
            0xc5,0xfe,0x6f,0x07,
            0xc5,0xfe,0x6f,0x4f,0x20,
            0xc5,0xfe,0x6f,0x57,0x40,
        };
        const auto entry = pc + program.size();
        if (opcode == 0x5e)
            program.insert(program.end(), {0xc5,uint8_t(destructive ? 0xfa : 0xf2),opcode,modrm});
        else
            program.insert(program.end(), {0xc4,0xe2,uint8_t(wide ? 0xf1 : 0x71),opcode,modrm});
        const auto trap = pc + program.size();
        program.insert(program.end(), {
            0xcc,                      // profile only arithmetic and service
            0x9f,                      // lahf
            0xc5,0xfe,0x7f,0x07,
            0xc5,0xfe,0x7f,0x4f,0x20,
            0xc5,0xfe,0x7f,0x57,0x40,
            0x0f,0xae,0x5f,0x60,0xcc,
        });
        State input{{{dst,11,12,13}, {lhs,21,22,23}, {rhs,31,32,33}, {mode}}};
        if (!wide)
            for (uint64_t i = 0; i < 3; ++i) input[i][0] |= (101 + i) << 32;
        Bytes reference{};
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, program);
            cpu->write(data, std::bit_cast<Bytes>(input));
            const auto id = cpu->create({.rip=pc, .rax=0xffffffffu, .rdi=data});
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto setup = cpu->run(id, 5, deadline);
            if (setup.reason != Reason::budget || setup.state.rip != entry)
                throw std::runtime_error("scalar setup");
            if (cpu == trial.get()) cpu->profile_frame(frame * 2);
            auto result = cpu->run(id, 512, deadline);
            if (cpu == trial.get()) cpu->profile_frame(frame * 2 + 1);
            if (opcode == 0x5e && !uint32_t(rhs << 1) && modrm == 0xc2) {
                if (result.reason != Reason::fault || result.detail != "unsupported_vdivss" ||
                    result.state.rip != entry || result.trap_pc != entry)
                    throw std::runtime_error(name);
                continue;
            }
            if (result.reason != Reason::service || result.state.rip != trap + 1 ||
                result.trap_pc != trap) throw std::runtime_error(name);
            auto saved = cpu->run(id, 512, deadline);
            if (saved.reason != Reason::service || saved.state.rip != pc + program.size() ||
                saved.state.rax != 0x5700) throw std::runtime_error(name);
            Bytes output{};
            cpu->read(data, output);
            if (cpu == ref.get()) reference = output;
            else if (output != reference) throw std::runtime_error(name);
        }
        pc += program.size();
    };

    // Cancellation distinguishes fused from separately rounded products.
    constexpr uint64_t a = 0x3ff0000000000001, b = 0x3feffffffffffffe;
    constexpr uint64_t one = 0x3ff0000000000000, neg = 0xbff0000000000000;
    probe(0, "VFMADD213SD", 0xa9, true, a, b, neg);
    probe(1, "VFMSUB213SS", 0xab, false, 0x3f800001, 0x3f7ffffe, 0x3f800000);
    probe(2, "VFMSUB213SD", 0xab, true, a, b, one);
    probe(3, "VFNMADD213SS", 0xad, false, 0x3f800001, 0x3f7ffffe, 0x3f800000);
    probe(4, "VFNMADD213SD", 0xad, true, a, b, one);
    probe(5, "VFNMSUB213SS", 0xaf, false, 0x3f800001, 0x3f7ffffe, 0xbf800000);
    probe(6, "VFNMSUB213SD", 0xaf, true, a, b, neg);
    probe(7, "VDIVSS", 0x5e, false, 0, 0x3f800000, 0x40400000);
    probe(8, "VFMADD213SS baseline", 0xa9, false, 0x3f800001, 0x3f7ffffe, 0xbf800000);
    probe(9, "SD rhs alias", 0xad, true, one, neg, 0, 0x1fa4, 0xc0);
    probe(10, "SD signed zero", 0xaf, true, 0, one, 0);
    probe(11, "SD bounds", 0xab, true, 623ULL << 52, (1523ULL << 52) - 1, neg);
    probe(12, "VDIVSS rhs alias", 0x5e, false, 0x40400000, 0x3f800000, 0, 0x1fa4, 0xc0);

    probe(13, "SD sNaN", 0xad, true, 0xfff0000000000042, one, neg);
    probe(14, "SD qNaN", 0xaf, true, one, 0x7ff8000000001234, neg);
    probe(15, "SD denormal", 0xab, true, one, one, 1);
    probe(16, "SD below bound", 0xa9, true, (623ULL << 52) - 1, one, neg);
    probe(17, "SD above bound", 0xab, true, one, 1523ULL << 52, neg);
    probe(18, "SS invalid", 0xaf, false, 0, 0x7f800000, 0);
    probe(19, "SD precision clear", 0xad, true, a, a, one, 0x1f84);
    probe(20, "VDIVSS destructive", 0x5e, false, 0x40c00000, 0, 0x40400000, 0x1fa4, 0xc2, true);
    probe(21, "VDIVSS outside bound", 0x5e, false, 0, 0x3f800000, 0x20000000);
    probe(22, "VDIVSS negative zero divisor", 0x5e, false, 0, 0x3f800000, 0x80000000);
}
}

int main() try {
    differential();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
