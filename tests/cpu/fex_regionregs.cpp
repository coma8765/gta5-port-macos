#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096;
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    constexpr uint8_t program[]{
        0x48,0x8d,0x40,1,        // lea rax,[rax+1]
        0x48,0x8d,0x52,2,        // lea rdx,[rdx+2]
        0x4d,0x8d,0x40,3,        // lea r8,[r8+3]
        0x4d,0x8d,0x49,4,        // lea r9,[r9+4]
        0x48,0x01,0xc2,          // add rdx,rax
        0x49,0x89,0xc3,          // mov r11,rax
        0x48,0x89,0xd0,          // mov rax,rdx
        0x4c,0x89,0xda,          // mov rdx,r11
        0x49,0xd3,0xe0,          // shl r8,cl
        0x4d,0x0f,0xaf,0xc8,     // imul r9,r8
        0x49,0x39,0xf1,          // cmp r9,rsi
        0x72,4,                  // jb service
        0x48,0x8d,0x40,5,        // lea rax,[rax+5]
        0xcc,0x9c,0x59,0xcc,     // service, pushfq, pop rcx, service
    };
    constexpr uint64_t loads = code+128, missing = data+4096;
    constexpr uint8_t memory[]{
        0x48,0xb8,1,2,3,4,5,6,7,8,  // movabs rax,0x0807060504030201
        0x49,0x89,0xc3,             // mov r11,rax
        0x48,0x8d,0x40,3,           // lea rax,[rax+3] (same slot, new value)
        0x4c,0x8b,0x07,             // mov r8,[rdi]
        0x4c,0x8b,0x4f,8,           // mov r9,[rdi+8] (fault and retry)
        0x4c,0x01,0xda,0xcc,        // add rdx,r11, service
    };
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
        cpu->write(code, program);
        cpu->write(loads, memory);
        cpu->write(missing-8, std::array<uint8_t,8>{23});
    }
    constexpr unsigned offsets[]{0,4,8,12,16,19,22,25,28,31,35,38,40,44};
    auto probe = [&](bool taken, unsigned cut, bool stop) {
        const uint64_t seed = 0x9876543200000000ULL + cut;
        Registers input{.rip=code, .rsp=data+4096, .rax=seed, .r11=7,
                        .rsi=taken ? UINT64_MAX : 0, .rdx=~seed, .rcx=1, .r8=seed+2, .r9=seed+9};
        auto a = ref->create(input), b = trial->create(input);
        auto compare = [&](unsigned budget, Reason reason, unsigned offset, uint64_t checkpoint = 0) {
            auto limit = std::chrono::steady_clock::now() + 5s;
            auto x = ref->run(a, budget, limit, checkpoint);
            auto y = trial->run(b, budget, limit, checkpoint);
            if (state(x) != state(y) || x.reason != reason || x.state.rip != code + offset) {
                std::fprintf(stderr, "taken=%d cut=%u stop=%d rip=%llx/%llx\n",
                             taken, cut, stop, x.state.rip, y.state.rip);
                throw std::runtime_error("region register mismatch");
            }
        };
        if (cut) {
            const auto offset = taken && cut == 12 ? 44 : offsets[cut];
            compare(stop ? 64 : cut, stop ? Reason::stopped : Reason::budget,
                    offset, stop ? code+offset : 0);
        }
        compare(64, Reason::service, 45);
        compare(64, Reason::service, 48);
    };
    trial->profile_frame(0);
    probe(false, 0, false);
    trial->profile_frame(1);
    probe(true, 0, false);
    trial->profile_frame(2);
    for (bool taken : {false, true})
        for (bool stop : {false, true})
            for (unsigned cut = 1; cut <= 13 - unsigned(taken); ++cut)
                probe(taken, cut, stop);
    trial->profile_frame(3);
    for (unsigned cut : {0, 1, 2, 3, 4, 5}) {
        Registers input{.rip=loads, .rsp=data+1024, .rax=~0ULL, .rdi=missing-8, .r11=29,
                        .rdx=42, .r8=11, .r9=12};
        auto a = ref->create(input), b = trial->create(input);
        auto compare = [&](unsigned budget, Reason reason) {
            auto limit = std::chrono::steady_clock::now() + 5s;
            auto x = ref->run(a, budget, limit), y = trial->run(b, budget, limit);
            if (state(x) != state(y) || x.reason != reason)
                throw std::runtime_error("TLB register mismatch");
            return x;
        };
        if (!cut) {
            auto fault = compare(64, Reason::fault);
            if (fault.state.rip != loads+20 || fault.fault_address != missing ||
                fault.state.r8 != 23 || fault.state.r9 != 12)
                throw std::runtime_error("wrong TLB fault");
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->map(missing, 4096, 6);
                cpu->write(missing, std::array<uint8_t,8>{41});
            }
        } else {
            compare(cut, Reason::budget);
        }
        auto end = compare(64, Reason::service);
        if (end.state.r8 != 23 || end.state.r9 != 41 || end.state.rax != 0x0807060504030204 ||
            end.state.r11 != 0x0807060504030201 || end.state.rdx != end.state.r11 + 42)
            throw std::runtime_error("wrong TLB retry");
    }
    trial->profile_frame(4);
    ref->cancel();
    trial->cancel();
    const Registers pending{.rip=code, .rax=1, .rcx=1};
    const auto limit = std::chrono::steady_clock::now() + 5s;
    auto x = ref->run(ref->create(pending), 64, limit);
    auto y = trial->run(trial->create(pending), 64, limit);
    if (state(x) != state(y) || x.reason != Reason::cancelled || x.state.rip != code)
        throw std::runtime_error("cancelled entry changed state");
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
