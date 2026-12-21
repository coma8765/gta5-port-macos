#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, data = 0x100004000, size = 16384;
constexpr uint64_t neighbor = data + size, end = neighbor + size, collision = data + (1 << 20);
constexpr uint64_t slot = data + 128, second = slot + 64, third = slot + 128;
using Bytes = std::vector<uint8_t>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

// Ascending addresses in the instruction stream are deliberately avoided:
// these loads must retain an older proof or probe the page again.
enum Program { deep, slice, alias, store, upgrade, base, indexed, reverse, stack, pop_rsp, oldest };
const Bytes programs[]{
    // Load [rdi], [rsi], [rdx], [rdi] into RAX, R8, R9, RCX.
    {0x48,0x8b,7, 0x4c,0x8b,6, 0x4c,0x8b,0x0a, 0x48,0x8b,0x0f},
    {0x48,0x8b,7, 0x4c,0x8b,6, 0x4c,0x8b,0x0a, 0x8b,0x4f,4},
    // Store through an alias of the original base before reloading.
    {0x48,0x8b,7, 0x4c,0x89,6, 0x4c,0x8b,0x0a, 0x48,0x8b,0x0f},
    {0x48,0x89,7, 0x4c,0x8b,6, 0x4c,0x8b,0x0a, 0x4c,0x89,7},
    {0x48,0x8b,7, 0x4c,0x8b,6, 0x4c,0x8b,0x0a, 0x4c,0x89,7},
    // Replace RDI, or overwrite just CL of an index.
    {0x48,0x8b,7, 0x4c,0x8b,6, 0x4c,0x8b,0x0a, 0x48,0x89,0xef, 0x48,0x8b,0x0f},
    {0x48,0x8b,4,0x0f, 0x4c,0x8b,6, 0x4c,0x8b,0x0a, 0xb1,8, 0x48,0x8b,4,0x0f},
    {0x48,0x8b,0x47,32, 0x4c,0x8b,0x47,16, 0x4c,0x8b,0x0f},
    // push rax, push rdx, overwrite the first slot through RSI, pop r8, pop r9.
    {0x50,0x52, 0x4c,0x89,6, 0x41,0x58, 0x41,0x59},
    // A loaded RSP replaces the incremented stack pointer.
    {0x50,0x5c,0x59},
    // Descend through six distinct slots, then revisit the oldest one.
    {0x48,0x8b,0x47,80, 0x48,0x8b,0x47,64, 0x48,0x8b,0x47,48,
     0x48,0x8b,0x47,32, 0x48,0x8b,0x47,16, 0x48,0x8b,7, 0x48,0x8b,0x4f,80},
};
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        for (auto address : {data, neighbor, collision}) {
            cpu->map(address, size, 6);
            std::array<uint8_t, size> pattern{};
            for (size_t i = 0; i < pattern.size(); ++i)
                pattern[i] = uint8_t((address >> 14) + i * 13);
            cpu->write(address, pattern);
        }
        uint64_t pc = code;
        for (auto bytes : programs) {
            bytes.push_back(0xcc);
            cpu->write(pc, bytes);
            pc += 32;
        }
    }
    auto permissions = [&](unsigned flags) {
        for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, size, flags);
    };
    unsigned seq = 0;
    auto run = [&](Program p, uint64_t rdi, uint64_t rsi, unsigned fault = 0, bool cut = false) {
        const auto pc = code + 32 * p;
        const Registers regs{.rip=pc, .rsp=slot+16, .rax=end, .rdi=rdi, .rsi=rsi, .rdx=third,
                             .r8=0x123456789abcdef0ULL, .rbp=end};
        const auto a = ref->create(regs), b = trial->create(regs);
        auto step = [&](unsigned budget, Reason reason, unsigned offset) {
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            const auto x = ref->run(a, budget, deadline);
            trial->profile_frame(seq++);
            const auto y = trial->run(b, budget, deadline);
            trial->profile_frame(seq++);
            if (x.reason != reason || state(x) != state(y) ||
                (offset ? x.state.rip != pc + offset : x.trap_pc != pc + programs[p].size())) {
                std::fprintf(stderr, "program=%u budget=%u offset=%u\n", unsigned(p), budget, offset);
                throw std::runtime_error("validated range exit mismatch");
            }
            for (auto address : {data, neighbor, collision}) {
                std::array<uint8_t, size> left{}, right{};
                ref->read(address, left);
                trial->read(address, right);
                if (left != right) throw std::runtime_error("validated range contents mismatch");
            }
        };
        if (cut) {
            step(3, Reason::budget, 9);
            permissions(4);
            step(64, Reason::fault, 9);
            permissions(6);
            step(64, Reason::service, 0);
        } else {
            step(64, fault ? Reason::fault : Reason::service, fault);
        }
    };
    run(oldest, slot, second);
    run(deep, slot, second);
    run(slice, slot, second);
    run(alias, slot, slot);
    run(store, slot, second);
    run(reverse, slot, second);
    run(stack, slot, slot+8);
    run(pop_rsp, slot, second, 2);
    run(base, slot, second, 12);
    run(indexed, end-8, second, 12);
    permissions(4);
    run(upgrade, slot, second, 9);
    permissions(6);
    run(reverse, data-16, second, 8); // underflow into an unmapped page
    run(reverse, neighbor-8, second);  // adjacent guest mappings
    run(reverse, neighbor-4, second);  // split the last load across two pages
    run(deep, slot, collision+128);    // same direct-mapped TLB slot
    run(store, slot, second, 0, true); // independent entry after a downgrade
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
