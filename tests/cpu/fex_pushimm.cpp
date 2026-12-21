#include "ps5/cpu.hpp"

#include <algorithm>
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
constexpr uint64_t code = 0x180000, stack = 0x100004000, extent = 16384, top = stack + extent;
using Stack = std::array<uint8_t, extent>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack, extent, 6);
    }
    uint64_t pc = code;
    unsigned frame = 0;
    auto exercise = [&](std::vector<uint8_t> op, uint64_t value) {
        std::vector<uint8_t> bytes{0x4d,0x39,0xc8}; // CMP r8,r9 seeds flags
        bytes.insert(bytes.end(), op.begin(), op.end());
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // INT3, PUSHFQ, POP RCX, INT3
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);

        auto run = [&](uint64_t sp, unsigned budget = 64, bool protect = false, bool profile = false) {
            Stack expected;
            expected.fill(0xa5);
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->write(stack, expected);
                if (protect) cpu->protect_data(stack, extent, 4);
            }
            Registers regs{.rip=pc, .rsp=sp, .rax=42, .r8=0, .r9=1};
            auto a = ref->create(regs), b = trial->create(regs);
            auto compare = [&](unsigned count, Reason reason) {
                const auto deadline = std::chrono::steady_clock::now() + 3s;
                auto x = ref->run(a, count, deadline), y = trial->run(b, count, deadline);
                if (x.reason != reason || state(x) != state(y))
                    throw std::runtime_error("PUSH exit or flags mismatch");
                return x;
            };
            auto verify = [&](const Exit& e, bool pushed) {
                if (e.state.rsp != sp - (pushed ? 8 : 0)) throw std::runtime_error("wrong PUSH RSP");
                if (pushed) {
                    auto word = std::bit_cast<std::array<uint8_t,8>>(value);
                    std::copy(word.begin(), word.end(), expected.begin() + (sp - 8 - stack));
                }
                for (auto* cpu : {ref.get(), trial.get()}) {
                    Stack actual;
                    cpu->read(stack, actual);
                    if (actual != expected) throw std::runtime_error("wrong PUSH bytes or adjacent write");
                }
            };
            if (protect || sp == stack) {
                auto fault = compare(64, Reason::fault);
                if (fault.state.rip != pc + 3 || fault.fault_address != sp - 8 ||
                    fault.detail != (protect ? "write_protected" : "write_unmapped"))
                    throw std::runtime_error("wrong PUSH fault");
                verify(fault, false);
                if (protect)
                    for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(stack, extent, 6);
                return;
            }
            if (budget <= 2) {
                auto cut = compare(budget, Reason::budget);
                if (cut.state.rip != (budget == 1 ? pc + 3 : trap)) throw std::runtime_error("wrong budget PC");
                verify(cut, budget == 2);
            }
            if (profile) trial->profile_frame(frame++);
            auto done = compare(64, Reason::service);
            if (profile) trial->profile_frame(frame++);
            verify(done, true);
            if (done.trap_pc != trap || compare(64, Reason::service).trap_pc != trap + 3)
                throw std::runtime_error("wrong PUSH service PC");
        };
        run(top, 64, false, true);
        run(top - 1, 64, false, true);
        run(top, 1);
        run(top, 2);
        run(stack + 4096 + 3); // mapped, but crosses the guest page boundary
        run(stack);
        run(top, 64, true); // deny a previously writable translation
        run(top); // restore access
        pc += 16;
    };
    exercise({0x6a,0x00}, 0);
    exercise({0x6a,0x7f}, 127);
    exercise({0x6a,0x80}, 0xffffffffffffff80ULL);
    exercise({0x6a,0xff}, UINT64_MAX);
    exercise({0x41,0x6a,0x81}, 0xffffffffffffff81ULL);
    exercise({0x68,0xff,0xff,0xff,0x7f}, 0x7fffffff);
    exercise({0x68,0,0,0,0x80}, 0xffffffff80000000ULL);
    exercise({0x68,0xff,0xff,0xff,0xff}, UINT64_MAX);
    exercise({0x48,0x68,0x01,0x23,0x45,0x89}, 0xffffffff89452301ULL);
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
