#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, ops = code + 64;
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs, r.rax,
                    r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    constexpr uint8_t loop[]{
        0x83,0xc2,1, 0x83,0xe9,1, 0x75,0xf8, 0xcc, // add edx,1; sub ecx,1; jnz loop; int3
    };
    constexpr uint8_t mixed[]{
        0x83,0xc2,1, 0x8b,0x37,       // add edx,1; mov esi,[rdi]
        0x01,0xf2, 0x89,0x57,8,       // add edx,esi; mov [rdi+8],edx
        0xc5,0xf9,0xfe,0xc1,          // vpaddd xmm0,xmm0,xmm1 (lazy import with banks off)
        0x9f, 0x83,0xc2,4, 0xcc,      // lahf (reference); add edx,4; int3
    };
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
        cpu->write(code, loop);
        cpu->write(ops, mixed);
    }
    auto compare = [&](uint64_t pc, unsigned budget, uint64_t stop = 0, uint64_t service = 0,
                       uint64_t address = data, bool expired = false) {
        auto execute = [&](Engine& cpu) {
            std::array<uint8_t, 16> bytes{7,0,0,0,0,0,0,0,0xaa,0xbb,0xcc,0xdd};
            cpu.write(data, bytes);
            auto id = cpu.create({.rip=pc, .rdi=address, .rcx=700});
            if (service) cpu.set_service_stop(id, service);
            auto deadline = std::chrono::steady_clock::now() + (expired ? -1s : 5s);
            auto result = cpu.run(id, budget, deadline, stop);
            cpu.read(data, bytes);
            return std::pair{result, bytes};
        };
        auto [a, left] = execute(*ref);
        auto [b, right] = execute(*trial);
        if (state(a) != state(b) || left != right)
            throw std::runtime_error("budget mismatch pc=" + std::to_string(pc) + " budget=" + std::to_string(budget));
        return b;
    };
    // Cold link and warm backedges. Each crosses two 1024-instruction polls.
    trial->profile_frame(0);
    for (unsigned n : {1, 2}) {
        auto done = compare(code, 3073);
        if (done.reason != Reason::service || done.state.rdx != 700 || done.state.rcx)
            throw std::runtime_error("linked loop exit");
        trial->profile_frame(n);
    }
    for (unsigned n : {0,1,2,3,4,5,1023,1024,1025,1026,2047,2048,2049,2099,2100,2101})
        compare(code, n);
    compare(code, 1025, 0, 0, data, true);
    constexpr unsigned offsets[]{0,3,5,7,10,14,15,18};
    for (unsigned n = 1; n <= 7; ++n) {
        const auto cut = ops + offsets[n];
        auto result = compare(ops, n);
        if (result.reason != Reason::budget || result.state.rip != cut)
            throw std::runtime_error("short reservation");
        compare(ops, 512, cut);
        compare(ops, 512, 0, cut);
        compare(ops, 1025 + n);
    }
    compare(ops, 2, ops + 5);
    compare(ops, 4, ops + 7, ops + 5);
    compare(ops, 512, ops + 4);
    if (compare(ops, 2, 0, 0, data + 4096).reason != Reason::fault ||
        compare(ops, 4, 0, 0, data + 4092).reason != Reason::fault)
        throw std::runtime_error("fault refund");
    ref->cancel();
    trial->cancel();
    if (compare(code, 512).reason != Reason::cancelled) throw std::runtime_error("cancelled entry");
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
