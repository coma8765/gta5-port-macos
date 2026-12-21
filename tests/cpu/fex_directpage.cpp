#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, data = 0x100004000, page = 4096, split = data + 4 * page;
constexpr uint64_t collision = data + (1ULL << 20);
constexpr uint64_t fresh = 0x8877665544332211ULL;
using Word = std::array<uint8_t, 8>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    constexpr uint8_t stack[]{
        0x50,0x52,                             // push rax, push rdx
        0x48,0x8b,0x0c,0x24,                   // mov rcx,[rsp]
        0x48,0x8b,0x74,0x24,8,                 // mov rsi,[rsp+8]
        0x41,0x58,0x41,0x59,0xcc};             // pop r8, pop r9, int3
    constexpr uint8_t chain[]{
        0x48,0x8b,7, 0x48,0x8b,0,0xcc};        // mov rax,[rdi], mov rax,[rax], int3
    constexpr uint8_t stores[]{
        0x48,0x89,7, 0x48,0x89,0x57,8,0xcc};   // adjacent qword stores
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, page, 5);
        cpu->map(collision, page, 6);
        cpu->map(data, 8 * page, 6);
        cpu->protect_data(data, 8 * page, 6);
        cpu->map(split + 4 * page, page, 6);
        cpu->map(split + 5 * page, page, 4);
        cpu->write(code, stack);
        cpu->write(code + 32, chain);
        cpu->write(code + 64, stores);
    }

    auto run = [&](unsigned offset, uint64_t address, Reason reason, unsigned budget = 64) {
        const Registers initial{.rip=code + offset, .rsp=address, .rax=123, .rdi=address, .rdx=456};
        auto execute = [&](Engine& cpu) {
            return cpu.run(cpu.create(initial), budget, std::chrono::steady_clock::now() + 3s);
        };
        auto x = execute(*ref), y = execute(*trial);
        check(x.reason == reason && state(x) == state(y), "direct page exit mismatch");
        std::array<uint8_t, 10 * page> left{}, right{};
        ref->read(data, left);
        trial->read(data, right);
        check(left == right, "direct page contents mismatch");
        return y;
    };

    constexpr uint64_t target = data + 128;
    trial->profile_frame(0);
    run(0, data + page, Reason::service);
    for (auto* cpu : {ref.get(), trial.get()})
        cpu->write(data, std::bit_cast<Word>(target));
    run(32, data, Reason::service);
    run(64, target, Reason::service);
    trial->profile_frame(1);

    for (unsigned budget = 1; budget <= 6; ++budget)
        run(0, data + page + 8, Reason::budget, budget);
    check(run(0, data + 8, Reason::fault).state.rip == code + 1, "second push fault");
    check(run(64, split + 5 * page - 8, Reason::fault).state.rip == code + 67,
          "adjacent 4 KiB page permissions");

    // Invalidate a warmed translation and require a partial publication to
    // become visible before the dependent load reads the target.
    for (auto* cpu : {ref.get(), trial.get()})
        cpu->write(data, std::bit_cast<Word>(target));
    check(run(32, data, Reason::service).state.rax == 123, "warm dependent load");
    unsigned joins = 0;
    for (auto* cpu : {ref.get(), trial.get()}) {
        check(cpu->defer_gpu_writes(std::array{GpuWriteRange{target, 8}}, [&, cpu] {
            ++joins;
            check(cpu->memory().write(target, std::bit_cast<Word>(fresh)) == CopyResult::ok,
                  "GPU publication");
        }), "GPU fence");
    }
    check(run(32, data, Reason::service).state.rax == fresh && joins == 2, "stale dependent load");
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->write(data, std::bit_cast<Word>(split));
        cpu->write(split, std::bit_cast<Word>(fresh));
    }
    check(run(32, data, Reason::service).state.rax == fresh, "changed dependent page");
    // The second load collides with the first in the 256-entry page TLB.
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->write(data, std::bit_cast<Word>(collision));
        cpu->write(collision, std::bit_cast<Word>(~fresh));
    }
    check(run(32, data, Reason::service).state.rax == ~fresh, "dependent slot collision");
    run(64, split - 8, Reason::service);
    for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(split, 4 * page, 4);
    check(run(64, split - 8, Reason::fault).state.rip == code + 67, "stale writable page");
    for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(split, 4 * page, 6);
    run(64, split - 8, Reason::service);
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
