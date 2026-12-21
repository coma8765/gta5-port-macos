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
constexpr uint64_t code = 0x180000, target = code + 4096;
constexpr uint64_t stack = 0x100004000, extent = 16384, sp = stack + extent;
using Word = std::array<uint8_t, 8>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 8192, 5);
        cpu->map(stack, extent, 6);
        cpu->write(target, std::array<uint8_t,9>{0xb8,1,2,3,4,0xcc,0x9c,0x59,0xcc});
    }
    uint64_t pc = code;
    unsigned seq = 0;
    auto install = [&](std::vector<uint8_t> op) {
        std::vector<uint8_t> bytes{0x4d,0x39,0xc8}; // CMP r8,r9
        bytes.insert(bytes.end(), op.begin(), op.end());
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // PUSHFQ observer
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
        return trap;
    };
    auto run = [&](Registers regs, uint64_t trap, Reason why = Reason::service,
                   unsigned budget = 128, uint64_t stop = 0, bool service = false) {
        const auto a = ref->create(regs), b = trial->create(regs);
        if (service) {
            ref->set_service_stop(a, stop);
            trial->set_service_stop(b, stop);
        }
        auto compare = [&](unsigned n, uint64_t checkpoint, Reason expected) {
            auto deadline = std::chrono::steady_clock::now() + 3s;
            auto x = ref->run(a, n, deadline, checkpoint), y = trial->run(b, n, deadline, checkpoint);
            if (x.reason != expected || state(x) != state(y)) {
                std::fprintf(stderr, "retshift pc=%llx count=%llx frame=%u rax=%llx/%llx rcx=%llx/%llx\n",
                             regs.rip, regs.rcx, seq, x.state.rax, y.state.rax, x.state.rcx, y.state.rcx);
                throw std::runtime_error("retshift exit or flags");
            }
            return x;
        };
        if (why == Reason::service) trial->profile_frame(seq++);
        auto x = compare(budget, service ? 0 : stop, why);
        if (why == Reason::service) {
            trial->profile_frame(seq++);
            if (x.trap_pc != trap || compare(64, 0, Reason::service).trap_pc != trap + 3)
                throw std::runtime_error("retshift observer");
        }
        return x;
    };

    // Unhinted returns, including a byte-aligned stack and RET imm16.
    for (bool adjust : {false, true}) {
        install(adjust ? std::vector<uint8_t>{0xc2,0x10,0} : std::vector<uint8_t>{0xc3});
        for (const auto address : {sp - 128, sp - 127}) {
            Registers regs{.rip=pc, .rsp=address, .r8=0, .r9=1};
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(address, std::bit_cast<Word>(target));
            const auto after = address + (adjust ? 24 : 8);
            if (run(regs, target+5).state.rsp != after) throw std::runtime_error("RET pop");
            // PUSHFQ in the flags observer reuses the popped slot. Restore it before replay.
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(address, std::bit_cast<Word>(target));
            for (bool service : {false, true}) {
                auto e = run(regs, 0, Reason::stopped, 128, target, service);
                if (e.state.rsp != after || e.state.rip != target) throw std::runtime_error("RET checkpoint");
            }
            for (unsigned n : {1u,2u,3u}) run(regs, 0, Reason::budget, n);
            for (uint64_t bad : {uint64_t{0}, stack, target + 4096}) {
                for (auto* cpu : {ref.get(), trial.get()}) cpu->write(address, std::bit_cast<Word>(bad));
                const auto e = run(regs, 0, Reason::fault);
                if (e.state.rsp != after || e.fault_address != bad || e.state.rip != bad)
                    throw std::runtime_error("RET fetch ordering");
            }
        }
        for (auto address : {sp - 7, sp}) {
            auto e = run({.rip=pc, .rsp=address}, 0, Reason::fault);
            if (e.state.rsp != address || e.state.rip != pc + 3) throw std::runtime_error("RET stack fault");
        }
        pc += 16;
    }

    constexpr uint64_t values[]{0,0x80,0x8000,0x80000000,~0ULL,0xdeadbeef01234567ULL};
    for (uint8_t prefix : {0x66, 0, 0x48}) {
        std::vector<uint8_t> bytes;
        if (prefix) bytes.push_back(prefix);
        bytes.push_back(0x98);
        auto trap = install(bytes);
        for (uint64_t v : values) {
            auto e = run({.rip=pc, .rsp=sp, .rax=v, .r8=0, .r9=1}, trap);
            const uint64_t expected = prefix == 0x66 ? (v & ~0xffffULL) | uint16_t(int8_t(v)) :
                                      prefix ? uint64_t(int32_t(v)) : uint32_t(int16_t(v));
            if (e.state.rax != expected) throw std::runtime_error("sign extension");
        }
        pc += 16;
    }

    // ROL/ROR/SHL/SHR/SAL/SAR. Observe OF and CF before exiting and
    // compare all flags after transfer. Include CL aliased to the result.
    for (unsigned group : {0,1,4,5,6,7}) {
        for (bool wide : {false,true}) {
            for (bool alias : {false,true}) {
                std::vector<uint8_t> bytes;
                if (wide || !alias) bytes.push_back(0x40 | (wide ? 8 : 0) | !alias);
                bytes.insert(bytes.end(), {0xd3,uint8_t((alias ? 0xc1 : 0xc3) | (group << 3)),
                                            0x0f,0x90,0xc2, 0x0f,0x92,0xc0});
                auto trap = install(bytes);
                for (unsigned count : {0,1,2,7,31,32,33,63,64,65,255}) {
                    for (uint64_t seed : {0ULL,1ULL << 63}) {
                        const uint64_t value = seed ^ 0x529ad183a597b16eULL;
                        run({.rip=pc, .rsp=sp, .r11=value, .rcx=(value & ~255ULL) | count, .r8=seed, .r9=1}, trap);
                    }
                }
                pc += 16;
            }
        }
    }
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
