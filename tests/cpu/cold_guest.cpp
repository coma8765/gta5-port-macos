// Profile-free fixture for the first-touch compiler. The checked engine is
// the baseline until a native provider exists. Never count it as native.
#include "ps5/cpu.hpp"

#include <chrono>
#include <cstdio>
#include <stdexcept>

using namespace ps5::cpu;
namespace {
constexpr uint64_t base = 0x1900000;
constexpr uint8_t image[]{
    0x83, 0xc0, 0x01,  // add eax,1
    0x83, 0xe9, 0x01,  // sub ecx,1
    0x75, 0xf8,        // jnz base
    0xff, 0xe2,        // jmp rdx
    0xcc,              // wrong target
    0x9f,              // lahf (outside the initial native subset)
    0xcc,              // service
    0x83, 0xc0, 0x03,  // add eax,3
    0xcc               // service after resume
};

void verify(Engine& engine) {
    engine.map(base, 4096, 5);
    engine.write(base, image);
    auto thread = engine.create({.rip=base, .rdx=base+11, .rcx=5});
    for (unsigned trap : {12u, 16u}) {
        const auto result = engine.run(thread, 128, std::chrono::steady_clock::time_point::max());
        // SUB 1,1 sets ZF and PF. LAHF writes those bits and bit 1 to AH.
        if (result.reason != Reason::service || result.trap_pc != base+trap ||
            result.state.rip != base+trap+1 || result.state.rcx ||
            result.state.rax != (trap == 12 ? 0x4605u : 0x4608u))
            throw std::runtime_error("cold guest branch, flags or service resume mismatch");
    }
}
}

int main() try {
    verify(*unicorn());
    verify(*fexcore());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
