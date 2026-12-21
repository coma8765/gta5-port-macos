#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, stack = code + 4096, data = stack + 4096;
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
        for (uint8_t op = 0x40; op <= 0x4b; ++op) {
            entries.push_back(code + bytes.size());
            bytes.insert(bytes.end(), {0x48, 0x39, 0xf7}); // cmp rdi,rsi
            if (width == 64) {
                // cmovcc r8,[r9+rdx*2+8]
                bytes.insert(bytes.end(), {0x4d, 0x0f, op, 0x44, 0x51, 0x08});
            } else {
                bytes.insert(bytes.end(), {0x0f, op, 0x01}); // cmovcc eax,[rcx]
            }
            bytes.insert(bytes.end(), {0xcc, 0x9c, 0x5a, 0xcc});
        }
    }
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack, 4096, 6);
        cpu->map(data, 4096, 4);
        cpu->write(data, std::bit_cast<std::array<uint8_t, 8>>(src));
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
        const bool wide = form >= 12;
        const auto label = "CMOV condition " + std::to_string(form % 12) + (wide ? "/64" : "/32");
        for (unsigned i = 0; i < inputs.size(); ++i) {
            Registers start{.rip = entries[form], .rsp = stack + 4096, .rax = dst,
                            .rdi = inputs[i][0], .rsi = inputs[i][1], .rdx = 4,
                            .rcx = data, .r8 = dst, .r9 = data - 16};
            const auto a = ref->create(start), b = trial->create(start);
            const auto frame = 2 * (form * inputs.size() + i);
            trial->profile_frame(frame);
            const auto x = run(*ref, a), y = run(*trial, b);
            trial->profile_frame(frame + 1);
            if (x.reason != Reason::service || state(x) != state(y))
                throw std::runtime_error(label + " state mismatch at input " + std::to_string(i));
            const auto value = wide ? y.state.r8 : y.state.rax;
            taken |= value == (wide ? src : uint32_t(src));
            skipped |= value == (wide ? dst : uint32_t(dst));

            // Observe exported RFLAGS via PUSHFQ/POP RDX outside the counters.
            const auto fx = run(*ref, a), fy = run(*trial, b);
            if (fx.reason != Reason::service || state(fx) != state(fy))
                throw std::runtime_error(label + " flags mismatch");

            // Repeat every predicate with an unmapped operand. Even false
            // r32 moves must fault before clearing the upper destination.
            start.rcx += 4096;
            start.r9 += 4096;
            const auto u = run(*ref, ref->create(start)), v = run(*trial, trial->create(start));
            if (u.reason != Reason::fault || u.fault_address != data + 4096 ||
                u.state.rip != start.rip + 3 || u.state.rax != dst || u.state.r8 != dst ||
                state(u) != state(v))
                throw std::runtime_error(label + " operand fault mismatch at input " + std::to_string(i));
        }
        if (!taken || !skipped) throw std::runtime_error(label + " missing outcome");
    }
}
