#include "ps5/cpu.hpp"
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, stack = code + 8192;
struct Form { const char* name; uint8_t opcode; };
constexpr Form forms[]{
    {"add",0x04}, {"or",0x0c}, {"and",0x24}, {"sub",0x2c},
    {"xor",0x34}, {"cmp",0x3c}, {"test",0xa8},
};

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack - 4096, 4096, 6);
    }
    struct Case { const char* name; unsigned width; Registers start; uint64_t trap; };
    std::vector<Case> cases;
    auto append = [&](const char* name, unsigned width, uint64_t value, std::vector<uint8_t> op) {
        // SUB EDX,1 sets AF. Observe all flags after a separate service so
        // PUSHFQ and POP RCX cannot obscure a fallback in the tested pair.
        std::vector<uint8_t> bytes{0x83,0xea,1};
        bytes.insert(bytes.end(), op.begin(), op.end());
        const uint64_t pc = code + cases.size() * 16;
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc});
        if (bytes.size() > 16 || pc + 16 > code + 4096) throw std::runtime_error("case overflow");
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
        cases.push_back({name, width, {.rip=pc, .rsp=stack, .rax=value}, trap});
    };
    for (auto form : forms) {
        for (unsigned width : {1u,2u,4u,8u}) {
            const uint64_t sign = uint64_t{1} << (8 * width - 1);
            const uint64_t mask = sign | (sign - 1);
            const uint64_t upper = 0x887766558dbca500ULL & ~mask;
            struct Input { uint64_t value; uint32_t imm; };
            const Input inputs[]{
                {0,1}, {15,1}, {mask,1}, {sign-1,1}, {sign,1},
                {sign | 1,0x80008081}, {0x81,0xffffffff}, {0,0},
            };
            for (auto [value, imm] : inputs) {
                std::vector<uint8_t> op;
                if (width == 2) op.push_back(0x66);
                if (width == 8) op.push_back(0x48);
                op.push_back(form.opcode | (width != 1));
                for (unsigned i = 0; i < width && i < 4; ++i) op.push_back(uint8_t(imm >> (8 * i)));
                append(form.name, width, upper | value, op);
            }
        }
    }
    // OPRaw 85 without ModRM is near JNE. It must keep SUB's AF.
    append("jne", 0, 0, {0x0f,0x85,1,0,0,0,0x90});

    unsigned sequence = 0;
    for (const auto& [name, width, start, trap] : cases) {
        auto a = ref->create(start), b = trial->create(start);
        auto compare = [&](uint64_t site) {
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            auto x = ref->run(a, 64, deadline);
            auto y = trial->run(b, 64, deadline);
            if (x.reason != Reason::service || x.trap_pc != site || state(x) != state(y)) {
                std::fprintf(stderr, "%s width=%u pc=%llx ref=%llx/%llx trial=%llx/%llx\n",
                             name, width, start.rip, x.state.rax, x.state.rcx, y.state.rax, y.state.rcx);
                throw std::runtime_error("accumulator differential");
            }
            return y.state;
        };
        std::fprintf(stderr, "ACCUM_CASE %u %s %u\n", sequence, name, width);
        trial->profile_frame(sequence++);
        compare(trap);
        trial->profile_frame(sequence++);
        const auto flags = compare(trap + 3).rcx;
        if (!width && !(flags & 16)) throw std::runtime_error("near JNE cleared AF");
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
