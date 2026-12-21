#include "ps5/cpu.hpp"
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

int main() try {
    using namespace ps5::cpu;
    using namespace std::chrono_literals;
    setenv("PS5_FEX_REPLAY_AFTER", "1", 1);
    auto e = fexcore();
    e->map(0x10000, 4096, 5);
    e->map(0x20000, 4096, 6);
    constexpr uint8_t op[]{
        0x48,0x8b,0x07, // mov rax,[rdi]
        0x48,0x01,0xd0, // add rax,rdx
        0x48,0x89,0x07, // mov [rdi],rax
        0xeb,0xf5,      // jmp back
    };
    e->write(0x10000, op);
    enable_native_instruction_guard(*e);
    auto id = e->create({.rip = 0x10000, .rdi = 0x20000, .rdx = 7});
    for (unsigned i = 1; i <= 2; ++i) {
        e->profile_frame(i);
        auto out = e->run(id, 512, std::chrono::steady_clock::now() + 5s);
        if (out.reason != Reason::budget || out.state.rax != i * 128 * 7 || out.state.rip != 0x10000)
            throw std::runtime_error("diagnostic replay changed source");
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
