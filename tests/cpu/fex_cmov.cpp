#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, stack = code + 4096;
constexpr uint64_t dst = 0xdeadbeef81234567, src = 0x98765432fedcba98;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address,
                    r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx,
                    r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() {
    auto ref = unicorn(), trial = fexcore();
    std::vector<uint8_t> bytes;
    std::vector<uint64_t> entries;
    for (unsigned width : {32, 64}) {
        for (uint8_t op = 0x40; op <= 0x4f; ++op) {
            entries.push_back(code + bytes.size());
            bytes.insert(bytes.end(), {0x48, 0x39, 0xf7}); // cmp rdi,rsi
            if (width == 64) bytes.push_back(0x4d); // r8,r9 instead of eax,ecx
            bytes.insert(bytes.end(), {0x0f, op, 0xc1, 0xcc, 0x9c, 0x5a, 0xcc});
        }
    }
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack, 4096, 6);
        cpu->write(code, bytes);
    }

    // Equality, borrow, odd parity and signed overflow cover both outcomes
    // of every condition. Seed both upper halves even for the false r32 path.
    constexpr std::array<std::array<uint64_t, 2>, 4> inputs{{
        {0, 0}, {0, 1}, {1, 0}, {1ULL << 63, 1},
    }};
    auto run = [](Engine& cpu, unsigned id) {
        return cpu.run(id, 128, std::chrono::steady_clock::now() + 3s);
    };
    for (unsigned form = 0; form < entries.size(); ++form) {
        bool taken = false, skipped = false;
        const bool wide = form >= 16;
        const auto label = "CMOV condition " + std::to_string(form % 16) + (wide ? "/64" : "/32");
        std::array<std::pair<unsigned, unsigned>, inputs.size()> threads{};
        trial->profile_frame(2 * form);
        for (unsigned i = 0; i < inputs.size(); ++i) {
            const Registers start{.rip = entries[form], .rsp = stack + 4096, .rax = dst,
                                  .rdi = inputs[i][0], .rsi = inputs[i][1], .rcx = src,
                                  .r8 = dst, .r9 = src};
            auto& [a, b] = threads[i];
            a = ref->create(start);
            b = trial->create(start);
            const auto x = run(*ref, a), y = run(*trial, b);
            if (x.reason != Reason::service || state(x) != state(y))
                throw std::runtime_error(label + " state mismatch at input " + std::to_string(i));
            const auto value = wide ? y.state.r8 : y.state.rax;
            taken |= value == (wide ? src : uint32_t(src));
            skipped |= value == (wide ? dst : uint32_t(dst));
        }
        trial->profile_frame(2 * form + 1);
        if (!taken || !skipped) throw std::runtime_error(label + " missing outcome");

        // Resume after INT3 to observe RFLAGS with PUSHFQ/POP RDX outside
        // the measured interval, including AF and PF after lazy flag export.
        for (const auto& [a, b] : threads) {
            const auto x = run(*ref, a), y = run(*trial, b);
            if (x.reason != Reason::service || state(x) != state(y))
                throw std::runtime_error(label + " flags mismatch");
        }
    }
}
