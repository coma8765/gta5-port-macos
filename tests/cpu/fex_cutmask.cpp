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
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
constexpr uint64_t code = 0x190000, memory = code + 3584, data = code + 4096;
constexpr unsigned lengths[]{2, 3, 8, 16, 31, 32, 33, 34, 65};

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

struct Block {
    Bytes bytes;
    std::vector<uint64_t> sites;
    explicit Block(uint64_t pc, unsigned length) {
        // Repeatedly exceed the fast snapshot capacity and then start
        // again with one dirty register. SUB/ADC carry crosses a guard.
        const Bytes ops[]{
            {0x83,0xe8,2}, {0x11,0xc2}, {0x4c,0x8d,0x46,3}, {0x4c,0x8d,0x4e,4},
            {0x4c,0x8d,0x5e,5}, {0x48,0x8d,0x6e,6}, {0x48,0x8d,0x76,1}, {0x48,0x8d,0x49,1},
        };
        for (unsigned i = 0; i + 1 < length; ++i) {
            sites.push_back(pc + bytes.size());
            const auto& op = ops[i % std::size(ops)];
            bytes.insert(bytes.end(), op.begin(), op.end());
        }
        // End the exact-length block with a taken jump. A skipped byte
        // traps separately if the dynamic cut changes control flow.
        sites.push_back(pc + bytes.size());
        bytes.insert(bytes.end(), {0xeb,2,0xcc,0xcc});
        sites.push_back(pc + bytes.size());
        bytes.push_back(0xcc);
    }
};
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    std::vector<Block> blocks;
    for (auto length : lengths) blocks.emplace_back(code + 320*blocks.size(), length);
    constexpr uint8_t access[]{
        0x83,0xc2,1, 0x8b,0x37, 0x01,0xf2, 0x89,0x57,8, 0xcc,
    };
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
        for (const auto& block : blocks) cpu->write(block.sites.front(), block.bytes);
        cpu->write(memory, access);
    }

    auto probe = [&](uint64_t pc, uint64_t budget, uint64_t stop, uint64_t service,
                     Reason reason, uint64_t site, uint64_t address = data) {
        Registers regs{.rip=pc, .rsp=data+4096, .rax=1, .rdi=address, .rdx=42, .rcx=700};
        auto run = [&](Engine& cpu) {
            auto id = cpu.create(regs);
            if (service) cpu.set_service_stop(id, service);
            return cpu.run(id, budget, Clock::now() + 5s, stop);
        };
        const auto a = run(*ref), b = run(*trial);
        std::array<uint8_t,16> left{}, right{};
        ref->read(data, left);
        trial->read(data, right);
        if (a.reason != reason || (reason == Reason::service ? a.trap_pc : a.state.rip) != site ||
            state(a) != state(b) || left != right) {
            std::fprintf(stderr, "cut mismatch pc=%llx budget=%llu stop=%llx service=%llx rip=%llx/%llx\n",
                         pc, budget, stop, service, a.state.rip, b.state.rip);
            throw std::runtime_error("cut state or guest memory mismatch");
        }
        return b;
    };

    unsigned frame = 0;
    trial->profile_frame(frame++);
    for (const auto& block : blocks) {
        const auto& at = block.sites;
        const auto pc = at.front();
        const unsigned count = at.size() - 1;
        // Alternate short and long cuts in the same compiled block. Each
        // cut is exercised as budget, stop and service, then cleared on a
        // complete execution with a large remaining budget.
        for (unsigned j = 0; j < count; ++j) {
            unsigned i = j % 2 ? count - j/2 : 1 + j/2;
            probe(pc, i, 0, 0, Reason::budget, at[i]);
            probe(pc, 512, at[i], 0, Reason::stopped, at[i]);
            probe(pc, 512, 0, at[i], Reason::stopped, at[i]);
            probe(pc, 512, 0, 0, Reason::service, at.back());
        }
        trial->profile_frame(frame++);
        probe(pc, 512, at[1], at[count], Reason::stopped, at[1]);
        probe(pc, 512, at[count], at[1], Reason::stopped, at[1]);
        probe(pc, 1, at[count], at[count], Reason::budget, at[1]);
        // A deadline poll may slice the initial native run before the cut.
        probe(pc, 1025, at[count], 0, Reason::stopped, at[count]);
        trial->profile_frame(frame++);
    }

    for (auto* cpu : {ref.get(), trial.get()}) cpu->write(data, std::array<uint8_t,16>{7});
    // Refill after ADD must restore withheld budget only once. The second
    // access retries at a different RIP and cannot replay the first.
    const auto cold = probe(memory, 512, memory+7, memory+10, Reason::stopped, memory+7);
    check(cold.state.rdx == 50 && cold.state.rsi == 7, "refill replay");
    trial->profile_frame(frame++);
    const auto warm = probe(memory, 512, memory+10, memory+7, Reason::stopped, memory+7);
    check(state(cold) == state(warm), "warm refill mismatch");
    probe(memory, 1, memory+7, 0, Reason::budget, memory+3, data+4096);
    probe(memory, 3, 0, memory+10, Reason::budget, memory+7, data+4092);
    trial->profile_frame(frame++);
    probe(memory, 512, memory+7, 0, Reason::fault, memory+3, data+4096);
    probe(memory, 512, 0, memory+10, Reason::fault, memory+7, data+4092);
    trial->profile_frame(frame++);
    probe(memory, 128, 0, 0, Reason::service, memory+10);
    trial->profile_frame(frame++);
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
