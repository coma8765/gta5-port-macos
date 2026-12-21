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
constexpr uint64_t alias = data + 256 * 4096;
using Buffer = std::array<uint8_t, 128>;
using Bytes = std::vector<uint8_t>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

struct Case {
    const char* name;
    Bytes prefix, probe, tail;
    unsigned before, after;
    bool store = false;
};
const Case cases[]{
    // ADD overflows. Observe OF with CMOV and raw AF/PF via PUSHFQ.
    {"overflow", {0x83,0xc0,1}, {0x48,0x8b,0x17}, {0x4c,0x0f,0x40,0xca}, 1,1},
    // Different carry polarities and a zero masked shift count.
    {"borrow", {0x48,0x39,0xf0}, {0x48,0x8b,0x17}, {0x4c,0x0f,0x42,0xca}, 1,1},
    {"masked", {0x83,0xe8,1, 0xd3,0xe0}, {0x48,0x89,7}, {0x48,0x8b,0x17}, 2,1,true},
    // The effective address is itself dirty and is overwritten by the load.
    {"address", {0x4c,0x8d,0x47,8}, {0x4d,0x8b,0x00}, {0x4c,0x89,0xc2}, 1,1},
    // Simultaneous copies rotate RAX/RDX using R8, then store the old RAX.
    {"cycle", {0x49,0x89,0xc0, 0x48,0x89,0xd0, 0x4c,0x89,0xc2},
              {0x48,0x89,0x17}, {0x49,0x89,0xc1}, 3,1,true},
    {"duplicate", {0x49,0x89,0xc0, 0x49,0x89,0xc1, 0x48,0x89,0xc2},
                  {0x48,0x8b,7}, {0x4c,0x89,0xca}, 3,1},
    // Four live results plus Addr require the conservative path with x24 pinned.
    {"pressure", {0x48,0x8d,0x46,1, 0x48,0x8d,0x56,2, 0x4c,0x8d,0x46,3, 0x4c,0x8d,0x4e,4},
                 {0x48,0x8b,0x0f}, {0x49,0x8d,0x04,0x00, 0x4d,0x8d,0x1c,0x11}, 4,2},
    // The scalar probe collides with the vector source in the direct-mapped TLB.
    // A subsequent store exposes both restored halves of YMM0 after the refill.
    {"vector", {0xc5,0xfe,0x6f,6, 0x49,0x89,0xc0}, {0x48,0x8b,0x17},
               {0xc5,0xfe,0x7f,0x46,64}, 2,1},
};
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(code+4096, 4096, 6);
        cpu->map(data, extent, 6);
        cpu->map(alias, extent, 6);
        uint64_t pc = code;
        for (const auto& c : cases) {
            Bytes bytes = c.prefix;
            bytes.insert(bytes.end(), c.probe.begin(), c.probe.end());
            bytes.insert(bytes.end(), c.tail.begin(), c.tail.end());
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc});
            cpu->write(pc, bytes);
            pc += 64;
        }
    }

    unsigned seq = 0;
    uint64_t pc = code;
    for (const auto& c : cases) {
        std::fprintf(stderr, "RAM_LIVE_CASE %u %s %u %u\n", seq, c.name, c.before, c.after);
        // Retry the same compiled PC with a cold mapping, a warm mapping,
        // a denied or absent operand and finally a valid mapping after a cut.
        for (unsigned mode = 0; mode < 4; ++mode) {
            const bool fault = mode == 2;
            const bool cut = mode == 3;
            for (auto* cpu : {ref.get(), trial.get()}) {
                Buffer seed{};
                for (unsigned i = 0; i < seed.size(); ++i) seed[i] = uint8_t(seq + i * 31);
                cpu->write(data, seed);
                for (auto& x : seed) x ^= 0xa5;
                cpu->write(alias, seed);
                if (mode == 0 || (fault && c.store)) cpu->protect_data(data, extent, 4);
                if (mode == 0) cpu->protect_data(data, extent, 6);
            }
            Registers regs{.rip=pc, .rsp=code+8192, .rax=0x7fffffff,
                           .rdi=fault && !c.store ? data+extent : data, .rsi=alias,
                           .rdx=0x123456789abcdef0ULL, .rcx=32, .r8=0x1111, .r9=0x2222};
            auto a = ref->create(regs), b = trial->create(regs);
            auto step = [&](unsigned budget, Reason reason) {
                const auto deadline = std::chrono::steady_clock::now() + 3s;
                auto x = ref->run(a, budget, deadline), y = trial->run(b, budget, deadline);
                if (state(x) != state(y) || x.reason != reason ||
                    (reason != Reason::service && x.state.rip != pc + c.prefix.size()))
                    throw std::runtime_error(c.name);
            };
            trial->profile_frame(seq++);
            if (cut) step(c.before, Reason::budget);
            else step(128, fault ? Reason::fault : Reason::service);
            trial->profile_frame(seq++);
            if (cut) step(128, Reason::service);
            if (!fault) step(128, Reason::service); // PUSHFQ / POP RCX
            for (auto page : {data, alias}) {
                Buffer x{}, y{};
                ref->read(page, x);
                trial->read(page, y);
                if (x != y) throw std::runtime_error(c.name);
            }
            if (fault && c.store) {
                for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
                step(128, Reason::service); // retry the denied store without replaying the prefix
                step(128, Reason::service); // compare flags saved at the fault
            }
        }
        pc += 64;
    }
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
