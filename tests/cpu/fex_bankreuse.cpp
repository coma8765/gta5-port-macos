#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, stack = code + 8192;
constexpr uint64_t data = 0x100004000;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    constexpr uint8_t program[]{
        0xc5,0xfe,0x6f,0x1f,       // vmovdqu ymm3,[rdi]
        0xcc,
        0x48,0x83,0xc0,1,          // add rax,1
        0x49,0x89,0xc7,            // mov r15,rax (not exposed by Registers)
        0xc5,0xf9,0x6e,0xc0,       // vmovd xmm0,eax, clears high lanes
        0xc5,0xfc,0x57,0xd3,       // vxorps ymm2,ymm0,ymm3 (only ymm3 needs import)
        0xcc,
        0x9f,                      // LAHF in Unicorn, changes AH
        0x4d,0x89,0xf9,            // mov r9,r15
        0x49,0x89,0xc0,            // mov r8,rax
        0xc5,0xfe,0x7f,0x47,0x20,  // vmovdqu [rdi+32],ymm0
        0xc5,0xfe,0x7f,0x57,0x40,  // vmovdqu [rdi+64],ymm2
        0xc5,0xfe,0x7f,0x5f,0x60,  // vmovdqu [rdi+96],ymm3
        0xcc,
        0x48,0x83,0xc0,1,          // change RAX before a checked fault
        0x8b,0x16,                 // mov edx,[rsi] (unmapped)
    };
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
        cpu->write(code, program);
    }
    struct Pair { unsigned a, b; };
    auto step = [&](Pair ids, unsigned budget, Reason reason) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        auto a = ref->run(ids.a, budget, deadline);
        auto b = trial->run(ids.b, budget, deadline);
        check(a.reason == reason && state(a) == state(b), "bank handoff mismatch");
    };
    // Alternate contexts at identical guest PCs. A learned input mask must
    // fetch the current context's values, including the upper 128 bits.
    std::array<Pair, 5> threads{};
    for (unsigned i = 0; i < threads.size(); ++i) {
        Registers input{.rip=code, .rsp=stack, .rax=UINT64_MAX - i * 0x1234u,
                        .rdi=data + i * 128, .rsi=data + 4096, .rdx=0x12345, .rcx=0x9876};
        std::array<uint8_t,32> seed{};
        for (unsigned j = 0; j < seed.size(); ++j) seed[j] = uint8_t(13 * i + 7 * j);
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(input.rdi, seed);
        threads[i] = {ref->create(input), trial->create(input)};
        step(threads[i], 64, Reason::service);
    }
    trial->profile_frame(0);
    for (unsigned i = 0; i < threads.size(); ++i) {
        if (i >= 2) step(threads[i], i - 1, Reason::budget);
        step(threads[i], 64, Reason::service);
        trial->profile_frame(i + 1);
    }
    for (unsigned i = 0; i < threads.size(); ++i) {
        step(threads[i], 64, Reason::service);
        std::array<uint8_t,128> a{}, b{};
        ref->read(data + i * 128, a);
        trial->read(data + i * 128, b);
        check(a == b, "wrong YMM bank or partial lane update");
        step(threads[i], 64, Reason::fault);
    }
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
