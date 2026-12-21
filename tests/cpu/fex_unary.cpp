#include "ps5/cpu.hpp"

#include <chrono>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, stack = code + 8192;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

struct Encoding { uint8_t rex, rm; unsigned shift; };
struct Case { Registers input; uint64_t trap; };
struct Sample { unsigned ref, trial; uint64_t trap; };
}

int main() try {
    auto reference = unicorn(), candidate = fexcore();
    for (auto* cpu : {reference.get(), candidate.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack - 4096, 4096, 6);
    }

    // AL, AH, DIL, R11B (REX.W ignored), or EAX/R11D and RAX/R11.
    constexpr Encoding targets[]{{0, 0, 0}, {0, 4, 8}, {0x40, 7, 0}, {0x49, 3, 0}};
    std::vector<uint8_t> bytes;
    std::vector<std::vector<Case>> forms;
    for (unsigned group = 0; group < 4; ++group) {
        for (unsigned bits : {8u, 32u, 64u}) {
            auto& cases = forms.emplace_back();
            const uint64_t sign = 1ULL << (bits - 1);
            const uint64_t mask = sign | (sign - 1);
            for (auto [rex, rm, shift] : targets) {
                if (bits != 8 && (shift || rm == 7)) continue;
                const auto pc = code + bytes.size();
                if (bits != 8) rex = (bits == 64 ? 0x48 : 0) | (rm ? 0x41 : 0);
                bytes.insert(bytes.end(), {0x4d, 0x39, 0xc8}); // cmp r8,r9
                if (rex) bytes.push_back(rex);
                bytes.push_back((group < 2 ? 0xfe : 0xf6) + (bits != 8));
                bytes.push_back(0xc0 | (group << 3) | rm);
                const auto trap = code + bytes.size();
                bytes.insert(bytes.end(), {0xcc, 0x9c, 0x59, 0xcc}); // int3; pushfq; pop rcx; int3
                const uint64_t values[]{0, 1, 15, 16, sign - 1, sign, mask};
                for (uint64_t value : values) {
                    // Pair each result with both incoming carry states.
                    for (uint64_t lhs : {0ULL, 1ULL, 1ULL << 63}) {
                        const auto operand = (0xa5bcdef012345678ULL & ~(mask << shift)) | (value << shift);
                        Registers input{.rip = pc, .rsp = stack, .rax = operand, .rdi = operand,
                                        .r11 = operand, .r8 = lhs, .r9 = 1};
                        cases.push_back({input, trap});
                    }
                }
            }
        }
    }
    for (auto* cpu : {reference.get(), candidate.get()}) cpu->write(code, bytes);

    auto compare = [&](Sample s, unsigned offset) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        const auto x = reference->run(s.ref, 64, deadline);
        const auto y = candidate->run(s.trial, 64, deadline);
        if (x.reason != Reason::service || x.state.rip != s.trap + offset + 1 || state(x) != state(y))
            throw std::runtime_error("unary mismatch at " + std::to_string(s.trap + offset) +
                                     " context " + std::to_string(s.ref));
    };
    std::vector<Sample> samples;
    unsigned sequence = 0;
    candidate->profile_frame(sequence);
    for (const auto& cases : forms) {
        for (const auto& [input, trap] : cases) {
            samples.push_back({reference->create(input), candidate->create(input), trap});
            compare(samples.back(), 0);
        }
        candidate->profile_frame(++sequence);
    }
    // Observe all flags after the native-only profile intervals.
    for (auto sample : samples) compare(sample, 3);
} catch (const std::runtime_error& error) {
    if (std::string(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
