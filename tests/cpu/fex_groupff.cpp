#include "ps5/cpu.hpp"
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, target = code + 4096;
constexpr uint64_t data = 0x100004000, stack = data + 65536, extent = 16384, sp = stack + extent;
using Word = std::array<uint8_t, 8>;
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
struct Case {
    const char* name;
    std::vector<uint8_t> op;
    uint64_t value;
    uint64_t address = data + 3;
};
const Case cases[]{
    {"push_rsp", {0xff,0xf4,0x58}, 0},
    {"push_r11", {0x41,0xff,0xf3,0x58}, 0x123456789abcdef0ULL},
    {"push_ram", {0xff,0x37,0x58}, 0xabcdef0012345678ULL},
    {"call_rax", {0xff,0xd0}, target},
    {"call_r11", {0x41,0xff,0xd3}, target},
    {"call_ram", {0xff,0x17}, target},
    {"call_alias", {0xff,0x54,0x24,0xf8}, target, sp - 8},
    {"jmp_r11", {0x41,0xff,0xe3}, target + 1},
    {"jmp_ram", {0xff,0x27}, target + 1},
    {"jmp_sib", {0xff,0x64,0x4f,0xfc}, target + 1},
    {"inc32", {0xff,0x07}, 0x123456787fffffffULL, data},
    {"dec32", {0xff,0x0f}, 0x1234567880000000ULL, data},
    {"inc64", {0x48,0xff,0x07}, 0xffffffffffffffffULL, data},
    {"dec64", {0x48,0xff,0x0f}, 0x8000000000000000ULL, data},
};
}
int main() try {
    auto reference = unicorn(), trial = fexcore();
    for (auto* cpu : {reference.get(), trial.get()}) {
        cpu->map(code, 8192, 5);
        cpu->map(data, extent, 6);
        cpu->map(stack, extent, 6);
        cpu->write(target, std::array<uint8_t,5>{0xc3,0xcc,0x9c,0x59,0xcc});
        uint64_t pc = code;
        for (const auto& c : cases) {
            std::vector<uint8_t> program{0x4d,0x39,0xc8}; // cmp r8, r9
            program.insert(program.end(), c.op.begin(), c.op.end());
            program.insert(program.end(), {0xcc,0x9c,0x59,0xcc});
            cpu->write(pc, program);
            pc += 16;
        }
    }

    unsigned seq = 0;
    auto run = [&](unsigned i, uint64_t value, uint64_t address, Reason why, unsigned budget = 64,
                   uint64_t stop = 0, bool profile = false, bool carry = true) {
        const auto& c = cases[i];
        auto pc = code + i * 16;
        const Registers input{.rip=pc, .rsp=sp, .rax=value, .rdi=address, .r11=value,
                              .rcx=2, .r8=carry ? 0ULL : 1ULL, .r9=1};
        for (auto* cpu : {reference.get(), trial.get()}) {
            cpu->write(sp - 8, Word{});
            if (address == sp - 8 || address <= data + extent - 8)
                cpu->write(address, std::bit_cast<Word>(value));
        }
        auto a = reference->create(input), b = trial->create(input);
        auto compare = [&](unsigned count, uint64_t checkpoint, Reason expected) {
            auto x = reference->run(a, count, std::chrono::steady_clock::now() + 3s, checkpoint);
            auto y = trial->run(b, count, std::chrono::steady_clock::now() + 3s, checkpoint);
            if (x.reason != expected || state(x) != state(y)) throw std::runtime_error(c.name);
            for (uint64_t base : {data, sp - 16}) {
                std::array<uint8_t,16> left{}, right{};
                reference->read(base, left);
                trial->read(base, right);
                if (left != right) throw std::runtime_error(c.name);
            }
        };
        if (profile) trial->profile_frame(seq++);
        compare(budget, stop, why);
        if (profile) trial->profile_frame(seq++);
        if (why == Reason::service) compare(64, 0, Reason::service); // PUSHFQ observer
    };
    for (unsigned i = 0; i < std::size(cases); ++i) {
        const auto& c = cases[i];
        run(i, c.value, c.address, Reason::service, 64, 0, true);
        run(i, c.value, c.address, Reason::service, 64, 0, false, false);
    }
    for (unsigned i : {3u,5u,6u}) {
        for (unsigned n : {1u,2u,3u}) run(i, target, cases[i].address, Reason::budget, n);
        run(i, target, cases[i].address, Reason::stopped, 64, target);
    }
    for (auto bad : {uint64_t{0}, data, code + 8192}) {
        for (unsigned i : {3u,5u,7u,8u}) run(i, bad, cases[i].address, Reason::fault);
    }
    for (unsigned i : {2u,5u,8u}) run(i, target, data + extent, Reason::fault);
    for (auto* cpu : {reference.get(), trial.get()}) cpu->protect_data(stack, extent, 4);
    for (unsigned i : {0u,2u,3u,5u}) run(i, target, cases[i].address, Reason::fault);
    for (auto* cpu : {reference.get(), trial.get()}) {
        cpu->protect_data(stack, extent, 6);
        cpu->protect_data(data, extent, 4);
    }
    for (unsigned i = 10; i < std::size(cases); ++i) run(i, cases[i].value, data, Reason::fault);
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
