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
constexpr uint64_t next = data + extent, end = next + extent;
using Bytes = std::vector<uint8_t>;
using Buffer = std::array<uint8_t, 64>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

// All pairs use the same compiled PCs for in-page and boundary probes.
struct Pair { Bytes first, second; };
const Pair pairs[]{
    {{0x48,0x8b,7}, {0x4c,0x8b,0x47,8}}, // read qword, read adjacent qword
    {{0x48,0x89,7}, {0x4c,0x89,0x47,8}}, // write qword, write adjacent qword
    {{0x48,0x8b,7}, {0x4c,0x89,0x47,8}}, // read permission cannot authorize a store
    {{0x48,0x89,7}, {0x44,0x8b,0x47,8}}, // write qword, read next dword
    {{0x48,0x8b,0x47,0xf8}, {0x4c,0x8b,7}}, // negative displacement to zero
    {{0x48,0x8b,4,0x8f}, {0x4c,0x8b,0x44,0x8f,8}}, // [rdi+rcx*4] and +8
    {{0x48,0x8b,7, 0x48,0x89,0xf7}, {0x4c,0x8b,0x47,8}}, // replace base
    {{0x48,0x8b,4,0x0f, 0xb1,0x20}, {0x4c,0x8b,0x44,0x0f,8}}, // change CL
};
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(code + 4096, 4096, 6);
        // Adjacent guest mappings need not have adjacent host allocations.
        cpu->map(data, extent, 6);
        cpu->map(next, extent, 6);
        uint64_t pc = code;
        for (const auto& pair : pairs) {
            // LEA EDX,[RDX+1] reveals prefix replay without filling the live
            // snapshot's table slot. Also exercise arithmetic flags on SIB.
            Bytes bytes = pc == code + 5*32 ? Bytes{0x83,0xc2,1} : Bytes{0x8d,0x52,1};
            bytes.insert(bytes.end(), pair.first.begin(), pair.first.end());
            bytes.insert(bytes.end(), pair.second.begin(), pair.second.end());
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc});
            cpu->write(pc, bytes);
            pc += 32;
        }
    }
    unsigned seq = 0;
    auto probe = [&](unsigned pair, uint64_t address, const char* name, uint64_t denied = 0,
                     bool missing = false, bool cut = false) {
        const auto pc = code + 32*pair;
        const auto second = pc + 3 + pairs[pair].first.size();
        const auto trap = second + pairs[pair].second.size();
        const unsigned before = pair >= 6 ? 3 : 2;
        std::fprintf(stderr, "ADJACENT_CASE %u %s %u\n", seq, name, before);
        constexpr uint64_t starts[]{next-64, next, end-64};
        for (auto* cpu : {ref.get(), trial.get()}) {
            unsigned salt = seq;
            for (auto at : starts) {
                Buffer seed{};
                for (auto& v : seed) v = uint8_t(salt++ * 31 + 1);
                cpu->write(at, seed);
            }
            if (denied && !cut) cpu->protect_data(denied, extent, 4);
        }
        const Registers regs{.rip=pc, .rsp=code+8192, .rax=0x123456789abcdef0ULL,
                             .rdi=address, .rsi=end-8, .rdx=0x7fffffff, .rcx=2, .r8=0x8877665544332211ULL};
        auto a = ref->create(regs), b = trial->create(regs);
        auto step = [&](unsigned budget, Reason reason, uint64_t site) {
            auto deadline = std::chrono::steady_clock::now() + 3s;
            auto x = ref->run(a, budget, deadline), y = trial->run(b, budget, deadline);
            if (x.reason != reason || state(x) != state(y) || x.state.rdx != 0x80000000ULL ||
                (reason == Reason::service ? x.trap_pc : x.state.rip) != site)
                throw std::runtime_error(name);
            for (auto at : starts) {
                Buffer left{}, right{};
                ref->read(at, left);
                trial->read(at, right);
                if (left != right) throw std::runtime_error(name);
            }
        };
        trial->profile_frame(seq++);
        if (cut) step(before, Reason::budget, second);
        else if (denied || missing) step(128, Reason::fault, second);
        else step(128, Reason::service, trap);
        trial->profile_frame(seq++);
        if (missing) return;
        if (cut && denied) {
            // A proof held before a budget cut cannot survive a downgrade.
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(denied, extent, 4);
            step(128, Reason::fault, second);
        }
        if (denied)
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(denied, extent, 6);
        if (cut || denied) step(128, Reason::service, trap);
        step(128, Reason::service, trap+3); // compare saved RFLAGS via PUSHFQ / POP RCX
    };
    for (unsigned pair = 0; pair < 6; ++pair) {
        const int adjustment = pair == 4 ? 8 : pair == 5 ? -8 : 0;
        probe(pair, next-32 + adjustment, "same");
        probe(pair, next-16 + adjustment, "last");
        probe(pair, next-8 + adjustment, "neighbor");
        probe(pair, end-8 + adjustment, "absent", 0, true);
        probe(pair, next-29 + adjustment, "unaligned");
        probe(pair, next-32 + adjustment, "budget", 0, false, true);
    }
    probe(0, next-12, "split");
    probe(0, end-12, "split_fault", 0, true);
    probe(1, next-8, "denied", next);
    probe(2, next-32, "escalation", data);
    probe(1, next-32, "downgrade", data, false, true);
    probe(1, next-32, "restored");
    probe(6, next-32, "base", 0, true);
    probe(7, end-40, "index", 0, true);
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
