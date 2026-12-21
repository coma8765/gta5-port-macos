#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000;
auto state(const Exit& e) {
    return std::tuple{e.reason, e.detail, e.trap_pc, e.fault_address,
                      std::bit_cast<std::array<uint64_t, 12>>(e.state)};
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) cpu->map(code, 4096, 5);
    unsigned seq = 0;
    for (unsigned reg = 0; reg < 16; ++reg) {
        for (unsigned value : {0u, 0x7fffu, 0x8000u, 0xffffu}) {
            const uint64_t pc = code + 16 * seq;
            const uint8_t rex = reg >= 8 ? 0x49 : 0x48;
            const auto op = uint8_t(0xb8 | (reg & 7));
            // Seed every destination, including RSP, without relying on
            // the register subset exposed by Exit. No stack use here.
            std::vector<uint8_t> program{
                0x39,0xd2, // cmp edx,edx
                rex,op,0xbc,0x9a,0x78,0x56,0x34,0x12,0,0,
                0x66,
            };
            if (reg >= 8) program.push_back(0x41);
            program.insert(program.end(), {
                op,uint8_t(value),uint8_t(value >> 8),
                rex,0x8b,uint8_t(0xc0 | (reg & 7)), // mov rax,rN
                0xcc,0x9f,0xcc, // observe RAX, then flags
            });
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc,program);
            auto a = ref->create({.rip=pc}), b = trial->create({.rip=pc});
            auto compare = [&] {
                auto deadline = std::chrono::steady_clock::now() + 3s;
                auto x = ref->run(a,64,deadline), y = trial->run(b,64,deadline);
                if (state(x) != state(y) || x.reason != Reason::service)
                    throw std::runtime_error("word immediate exit");
                return x;
            };
            std::fprintf(stderr,"MOVNEXT_CASE %u %u %u\n", seq, reg, value);
            trial->profile_frame(seq++);
            auto result = compare();
            trial->profile_frame(seq++);
            if (result.state.rax != (0x123456780000ULL | value) ||
                result.state.rip != pc + program.size() - 2)
                throw std::runtime_error("word immediate merge");
            auto flags = compare();
            if ((flags.state.rax & 0xff00) != 0x4600 || flags.state.rip != pc + program.size())
                throw std::runtime_error("word immediate flags");
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
