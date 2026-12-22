#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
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

// Interleave probes between an initial check and a possible pointer reuse.
enum Program { exact, slice, forward, overwrite, upgrade, forward_store, base, indexed, oldest, evicted, field, downstream };
const Bytes programs[]{
    // Store RAX, store R8 (possibly aliasing), then reload all or part of RAX.
    {0x48,0x89,7, 0x4c,0x89,6, 0x48,0x8b,0x0f},
    {0x48,0x89,7, 0x4c,0x89,6, 0x8b,0x4f,4},
    {0x48,0x89,7, 0x4c,0x89,6, 0x48,0x8b,0x4f,8},
    {0x48,0x89,7, 0x4c,0x89,6, 0x48,0x89,0x17},
    // A load cannot authorize a store. A writable base cannot authorize
    // a store to a separately protected neighboring guest page.
    {0x48,0x8b,7, 0x4c,0x89,6, 0x48,0x89,0x17},
    {0x48,0x89,7, 0x4c,0x89,6, 0x48,0x89,0x57,8},
    // Change the base via the intervening load, or only CL of the index.
    {0x48,0x89,7, 0x48,0x8b,0x3e, 0x48,0x8b,0x0f},
    {0x48,0x89,4,0x0f, 0x4c,0x89,6, 0xb1,8, 0x48,0x8b,4,0x0f},
    // A/B/C/D/A retains A. A/B/C/D/E/A must evict it. The second
    // store can alias A without invalidating the translated address.
    {0x48,0x89,7, 0x4c,0x89,6, 0x4c,0x89,2, 0x4d,0x89,1, 0x48,0x8b,0x0f},
    {0x48,0x89,7, 0x4c,0x89,6, 0x4c,0x89,2, 0x4d,0x89,1, 0x4d,0x89,3, 0x48,0x8b,0x0f},
    // A, A+8, B, A+8. A successful adjacent probe can itself supply
    // the final pointer, including after a page change.
    {0x48,0x89,7, 0x48,0x89,0x47,8, 0x4c,0x89,6, 0x48,0x8b,0x4f,8},
    // Store A,C,B,A, then load B+24, B+16, B+8. Eliding the second
    // A must still make A the current base for adjacent selection.
    {0x48,0x89,7, 0x4c,0x89,2, 0x4c,0x89,6, 0x48,0x89,7,
     0x48,0x8b,0x4e,24, 0x48,0x8b,0x46,16, 0x48,0x8b,0x56,8},
};
}

int main(int argc, char** argv) try {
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
        const Registers regs{.rip=pc, .rsp=slot+16, .rax=end, .rdi=rdi, .r11=slot+256, .rsi=rsi,
                             .rdx=third, .r8=0x123456789abcdef0ULL, .r9=slot+192, .rbp=end};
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
                throw std::runtime_error("interleaved access exit mismatch");
            }
            for (auto address : {data, neighbor, collision}) {
                std::array<uint8_t, size> left{}, right{};
                ref->read(address, left);
                trial->read(address, right);
                if (left != right) throw std::runtime_error("interleaved access contents mismatch");
            }
        };
        if (cut) {
            step(2, Reason::budget, 6);
            permissions(4);
            step(64, Reason::fault, 6);
            permissions(6);
            step(64, Reason::service, 0);
        } else {
            step(64, fault ? Reason::fault : Reason::service, fault);
        }
    };
    if (argc != 1) {
        if (argc != 2 || std::string_view(argv[1]) != "--downstream") return 2;
        run(downstream, slot, second);
        return 0;
    }
    run(exact, slot, second);
    run(exact, slot, slot);
    run(slice, slot, slot);
    run(forward, slot, second);
    run(forward_store, slot, second);
    run(overwrite, slot, second);
    run(exact, slot, collision+128); // same direct-mapped TLB slot
    run(forward, neighbor-8, second);
    run(forward, neighbor-12, second); // unaligned split
    run(forward, end-8, second, 6);
    run(indexed, end-8, second, 9);
    // The first store supplies the new (unmapped) RDI via an alias.
    run(base, slot, slot, 6);
    permissions(4);
    run(upgrade, slot, neighbor, 6);
    permissions(6);
    for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(neighbor, size, 4);
    run(forward_store, neighbor-8, second, 6);
    for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(neighbor, size, 6);
    run(forward_store, neighbor-8, second);
    run(oldest, slot, second);
    run(oldest, slot, slot);
    run(evicted, slot, second);
    run(field, slot, slot+8);
    run(field, neighbor-8, neighbor);
    run(overwrite, slot, second, 0, true); // re-enter after permission downgrade
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
