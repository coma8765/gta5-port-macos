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

struct Case { Registers input; uint64_t trap; };
struct Sample { unsigned ref, trial; uint64_t trap; };
}

int main() try {
    auto reference = unicorn(), candidate = fexcore();
    for (auto* cpu : {reference.get(), candidate.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack - 4096, 4096, 6);
    }

    std::vector<uint8_t> bytes;
    std::vector<std::vector<Case>> forms;
    for (unsigned group : {4u, 5u, 7u}) { // SHL, SHR, SAR
        for (unsigned bits : {32u, 64u}) {
            const uint64_t sign = 1ULL << (bits - 1);
            const uint64_t values[]{0, 1, sign, sign - 1, ~0ULL, 0x529ad183a597b16eULL};
            for (bool immediate : {false, true}) {
                auto& cases = forms.emplace_back();
                for (unsigned count : {1u, 0u, 2u, 7u, 31u, 32u, 33u, 63u, 64u, 65u, 255u}) {
                    if (!immediate && count != 1) continue;
                    for (bool extended : {false, true}) {
                        const auto pc = code + bytes.size();
                        bytes.insert(bytes.end(), {0x4d, 0x39, 0xc8}); // cmp r8,r9
                        if (bits == 64 || extended)
                            bytes.push_back(0x40 | (bits == 64 ? 8 : 0) | extended);
                        bytes.push_back(immediate ? 0xc1 : 0xd1);
                        bytes.push_back(0xc0 | (group << 3) | (extended ? 3 : 0)); // R11 or RAX
                        if (immediate) bytes.push_back(count);
                        // Consume OF and CF in the same block, then inspect full RFLAGS separately.
                        bytes.insert(bytes.end(), {0x0f, 0x90, 0xc2, 0x0f, 0x92, 0xc1}); // seto dl; setb cl
                        const auto trap = code + bytes.size();
                        bytes.insert(bytes.end(), {0xcc, 0x9c, 0x59, 0xcc});
                        for (uint64_t value : values) {
                            // Force observable zero extension even for masked zero counts.
                            const auto operand = bits == 32 ? value | 0xabc0000000000000ULL : value;
                            Registers input{.rip = pc, .rsp = stack, .rax = operand, .r11 = operand,
                                            .r8 = extended ? 1ULL << 63 : 0ULL, .r9 = 1};
                            cases.push_back({input, trap});
                        }
                    }
                }
            }
        }
    }
    // A committed SHL precedes a protected SHR or SAR memory operand.
    const auto denied = code + bytes.size();
    bytes.insert(bytes.end(), {0xd1, 0xe0, 0xc1, 0x2f, 2, 0xcc,
                               0xd1, 0xe0, 0x48, 0xd1, 0x3f, 0xcc});
    for (auto* cpu : {reference.get(), candidate.get()}) {
        cpu->write(code, bytes);
        cpu->map(stack, 4096, 4);
    }

    auto compare = [&](Sample s, unsigned offset) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        const auto x = reference->run(s.ref, 64, deadline);
        const auto y = candidate->run(s.trial, 64, deadline);
        if (x.reason != Reason::service || x.state.rip != s.trap + offset + 1 || state(x) != state(y))
            throw std::runtime_error("shift mismatch at " + std::to_string(s.trap + offset) +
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
    for (auto pc : {denied, denied + 6}) {
        Registers input{.rip = pc, .rsp = stack, .rax = 3, .rdi = stack};
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        auto x = reference->run(reference->create(input), 64, deadline);
        auto y = candidate->run(candidate->create(input), 64, deadline);
        if (state(x) != state(y) || x.reason != Reason::fault || x.detail != "write_protected" ||
            x.state.rip != pc + 2 || x.fault_address != stack || x.state.rax != 6)
            throw std::runtime_error("shift memory boundary mismatch");
        candidate->profile_frame(++sequence);
    }
    // Observe all flags after the native-only profile intervals.
    for (auto sample : samples) compare(sample, 3);
} catch (const std::runtime_error& error) {
    if (std::string(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
