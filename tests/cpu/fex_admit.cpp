#include "ps5/cpu.hpp"

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

int main() try {
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    constexpr uint64_t code = 0x180000;
    for (auto* cpu : {ref.get(), trial.get()}) cpu->map(code, 4096, 5);
    unsigned seq = 0;
    auto pc = code;
    for (unsigned size : {7, 63, 64, 80}) {
        pc += 512;
        std::vector<uint8_t> bytes;
        for (unsigned i = 0; i < size; ++i)
            bytes.insert(bytes.end(), {0x83, 0xc2, 1}); // add edx,1
        bytes.push_back(0xcc);
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
        for (unsigned n : {1u, size / 2, size - 1, size}) {
            const auto boundary = pc + 3 * n;
            // Both checkpoints lie outside the block for budget cuts.
            for (unsigned mode = 0; mode < 3; ++mode) {
                auto run = [&](Engine& cpu) {
                    auto id = cpu.create({.rip=pc, .rdx=0xfffffff0});
                    cpu.set_service_stop(id, mode == 2 ? boundary : code + 4095);
                    return cpu.run(id, mode ? 512 : n, std::chrono::steady_clock::now() + 3s,
                                   mode == 1 ? boundary : code);
                };
                auto a = run(*ref);
                trial->profile_frame(seq++);
                auto b = run(*trial);
                trial->profile_frame(seq++);
                if (a.reason != (mode ? Reason::stopped : Reason::budget) || b.reason != a.reason ||
                    a.state.rip != boundary || b.state.rip != boundary || b.state.rdx != a.state.rdx) {
                    std::fprintf(stderr, "admission mismatch size=%u cut=%u mode=%u\n", size, n, mode);
                    return 1;
                }
            }
        }
    }
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
