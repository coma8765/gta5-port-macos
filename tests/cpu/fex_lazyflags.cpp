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
constexpr uint64_t code = 0x180000, data = 0x100004000, extent = 16384;
using Bytes = std::vector<uint8_t>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

struct Case {
    Bytes prefix;
    unsigned instructions;
    uint64_t initial;
};
const Case cases[]{
    {{0x83,0xc0,1}, 1, 0x7fffffff},                           // ADD, OF and AF set
    {{0x48,0x83,0xe8,1}, 1, 0},                              // SUB, borrow
    {{0x48,0x31,0xd0}, 1, 0x123456789abcdef0ULL},             // XOR, shared AF
    {{0x31,0xc0}, 1, 9},                                     // zero idiom
    {{0x83,0xe8,1, 0xff,0xc0}, 2, 0},                       // INC preserves CF
    {{0x83,0xc0,1, 0x49,0x89,0xc0, 0x48,0x89,0xd0}, 3, 15}, // copy, replace original
    {{0x83,0xc0,1, 0x48,0x89,0xd0}, 2, 0xff},               // no result alias remains
    {{0x83,0xc0,1, 0x48,0x8d,0x72,1, 0x4c,0x8d,0x42,2,
      0x4c,0x8d,0x4a,3, 0x48,0x8d,0x4a,4}, 5, 0xffffffff},  // oversized snapshot
};
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, extent, 6);
    }
    unsigned seq = 0;
    uint64_t pc = code;
    for (const auto& c : cases) {
        auto bytes = c.prefix;
        // Store, CMOVB, SETP, then inspect all exported flags after INT3.
        bytes.insert(bytes.end(), {0x48,0x89,0x07, 0x48,0x0f,0x42,0xf2,
                                   0x0f,0x9a,0xc0, 0xcc, 0x9c,0x59,0xcc});
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
        const auto boundary = pc + c.prefix.size();
        for (unsigned mode = 0; mode < 5; ++mode) {
            const Registers regs{.rip=pc, .rsp=data+extent, .rax=c.initial, .rdi=data,
                                 .rsi=7, .rdx=0x123456789abcdef1ULL, .rcx=13};
            const auto a = ref->create(regs), b = trial->create(regs);
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->write(data, std::array<uint8_t,8>{});
                if (mode == 4) cpu->protect_data(data, extent, 4);
            }
            if (mode == 3) {
                ref->set_service_stop(a, boundary);
                trial->set_service_stop(b, boundary);
            }
            auto check = [&](unsigned n, Reason reason, uint64_t rip, uint64_t stop = 0) {
                const auto end = std::chrono::steady_clock::now() + 3s;
                auto x = ref->run(a,n,end,stop), y = trial->run(b,n,end,stop);
                std::array<uint8_t,8> l{}, r{};
                ref->read(data, l);
                trial->read(data, r);
                if (state(x) != state(y) || x.reason != reason || x.state.rip != rip || l != r ||
                    (reason == Reason::fault && (x.fault_address != data || l != std::array<uint8_t,8>{})))
                    throw std::runtime_error("lazy flag exit, status or store mismatch");
            };
            const auto service = pc + bytes.size() - 3;
            std::fprintf(stderr, "LAZY_CASE %u %u %u\n", seq, c.instructions, mode);
            trial->profile_frame(seq++);
            if (!mode) check(64, Reason::service, service);
            else if (mode == 4) check(64, Reason::fault, boundary);
            else check(mode == 1 ? c.instructions : 64, mode == 1 ? Reason::budget : Reason::stopped,
                       boundary, mode == 2 ? boundary : 0);
            trial->profile_frame(seq++);
            if (mode == 3) {
                ref->set_service_stop(a, 0);
                trial->set_service_stop(b, 0);
            }
            if (mode == 4)
                for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
            if (mode) check(64, Reason::service, service);
            check(64, Reason::service, pc + bytes.size());
        }
        pc += 64;
    }
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
