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
constexpr uint64_t code = 0x180000, data = 0x100004000, alias = data + (256 * 4096), extent = 16384;
using Bytes = std::vector<uint8_t>;
using Buffer = std::array<uint8_t, 64>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    // Both pages use the same slot. The second read evicts the first
    // translation before a write to the original page. Keep OF and AF live.
    const Bytes collide{
        0x83,0xc0,1,                  // add eax,1
        0x48,0x8b,0x17,              // mov rdx,[rdi]
        0x4c,0x8b,0x06,              // mov r8,[rsi]
        0x4c,0x89,0x47,8,            // mov [rdi+8],r8
        0x4c,0x0f,0x40,0xca,         // cmovo r9,rdx
    };
    const Bytes vector{0xc5,0xfe,0x6f,7, 0xc5,0xfe,0x7f,6}; // vmovdqu ymm0,[rdi] / [rsi],ymm0
    const Bytes aligned{0x83,0xe8,1, 0x48,0x0f,0x42,0x17}; // sub eax,1 / cmovb rdx,[rdi]
    const Bytes narrow{0x0f,0xb7,7, 0x88,6}; // movzx eax,word [rdi] / mov [rsi],al
    // Read back the just-written word, then change the base to a colliding page.
    const Bytes repeat{0x48,0x89,7, 0x48,0x8b,0x17, 0x48,0x89,0xf7, 0x48,0x8b,0x0f};
    // Interleave stack and data probes, then read back the saved register.
    const Bytes stack{0x50, 0x48,0x8b,0x14,0x24, 0x48,0x8b,0x0f, 0x41,0x58};
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(code + 4096, 4096, 6);
        cpu->map(data, extent, 6);
        cpu->map(alias, extent, 6);
        uint64_t pc = code;
        for (auto bytes : {collide, vector, aligned, narrow, repeat, stack}) {
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc});
            cpu->write(pc, bytes);
            pc += 64;
        }
    }

    unsigned seq = 0;
    auto check = [&](unsigned program, uint64_t dst, uint64_t src, unsigned fault = 0, bool readonly = false) {
        const uint64_t pc = code + 64 * program;
        for (auto* cpu : {ref.get(), trial.get()}) {
            Buffer seed{};
            for (unsigned i = 0; i < seed.size(); ++i) seed[i] = uint8_t(i + seq + 1);
            cpu->write(data + extent - seed.size(), seed);
            for (auto& v : seed) v ^= 0xa5;
            cpu->write(alias + extent - seed.size(), seed);
            if (readonly) cpu->protect_data(data, extent, 4);
        }
        Registers regs{.rip=pc, .rsp=code+8192, .rax=0x7fffffff, .rdi=dst, .rsi=src,
                       .rdx=0x123456789abcdef0ULL, .r9=0x1111};
        auto a = ref->create(regs), b = trial->create(regs);
        auto run = [&](bool profile) {
            auto deadline = std::chrono::steady_clock::now() + 3s;
            auto x = ref->run(a, 128, deadline);
            if (profile) trial->profile_frame(seq++);
            auto y = trial->run(b, 128, deadline);
            if (profile) trial->profile_frame(seq++);
            if (state(x) != state(y) || x.reason != (fault ? Reason::fault : Reason::service) ||
                (fault && x.state.rip != pc + fault))
                throw std::runtime_error("RAM inline exit or register mismatch");
        };
        run(true);
        if (!fault) run(false); // observe RFLAGS via PUSHFQ/POP RCX
        for (auto page : {data, alias}) {
            Buffer x{}, y{};
            ref->read(page + extent - x.size(), x);
            trial->read(page + extent - y.size(), y);
            if (x != y) throw std::runtime_error("RAM inline memory mismatch");
        }
        if (readonly)
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
    };
    constexpr auto end = data + extent, other = alias + extent;
    check(0, end-19, other-23);
    check(0, end-16, other-16, 9, true); // denied write after both reads
    check(0, end-16, other-16);          // same compiled site after upgrade
    check(0, end-7, other-16, 3);         // crosses into an unmapped page
    check(0, end-16, other, 6);           // first load must remain committed
    check(1, end-32, other-35);
    check(1, end-32, other-31, 4);
    check(2, end-8, other);
    check(2, end-9, other);              // natural alignment required by native CMOV
    check(2, end, other, 3);             // false predicate still faults
    check(3, end-3, other-1);
    check(4, end-8, other-8);
    check(4, end-8, other, 9);
    check(5, end-8, other);
    // At a budget cut the old pointer cannot survive entry at the load.
    const Registers cut{.rip=code+256, .rax=42, .rdi=end-8, .rsi=other-8};
    const auto a = ref->create(cut), b = trial->create(cut);
    for (unsigned n : {1, 64}) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        auto x = ref->run(a, n, deadline), y = trial->run(b, n, deadline);
        if (state(x) != state(y) || x.reason != (n == 1 ? Reason::budget : Reason::service))
            throw std::runtime_error("RAM inline resume mismatch");
        if (n == 1) {
            const std::array<uint8_t, 8> changed{99};
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(end-8, changed);
        } else if (y.state.rdx != 99) throw std::runtime_error("stale RAM value");
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
