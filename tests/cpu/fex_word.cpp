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
struct Form {
    const char* name;
    uint8_t opcode;
    int group = -1;
};
constexpr Form forms[]{
    {"add-01",0x01}, {"add-03",0x03}, {"sub-29",0x29}, {"sub-2b",0x2b},
    {"cmp-39",0x39}, {"cmp-3b",0x3b}, {"test-85",0x85}, {"mov-89",0x89},
    {"mov-8b",0x8b}, {"add-83",0x83,0}, {"sub-83",0x83,5}, {"cmp-83",0x83,7},
    {"cmp-81",0x81,7}, {"mov-c7",0xc7,0},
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

    struct Input { uint16_t lhs, rhs; uint8_t imm; bool extended; };
    constexpr Input inputs[]{
        {0xffff, 1, 1, false}, {0x7fff, 1, 0xff, true},
        {0x8000, 1, 0x80, false}, {0, 0xffff, 0x7f, true},
        {0x8001, 0x8001, 0, false}, {0xff80, 0x0080, 0x80, true},
    };
    struct Case { const char* name; Registers start; uint64_t trap; };
    std::vector<Case> cases;
    uint64_t pc = code;
    for (auto form : forms) {
        for (auto [lhs, rhs, imm, extended] : inputs) {
            // Seed flags with CMP EAX,EDI. INT3 separates the native pair
            // from PUSHFQ/POP RCX so the observer cannot mask a fallback.
            std::vector<uint8_t> bytes{0x39,0xf8,0x66};
            if (extended) bytes.push_back(form.group < 0 ? 0x45 : 0x41);
            bytes.push_back(form.opcode);
            // SI and DX, or R9W and R8W. Group extensions occupy reg.
            const unsigned reg = form.group < 0 ? (extended ? 1 : 6) : form.group;
            bytes.push_back(0xc0 | (reg << 3) | (extended ? 0 : 2));
            if (form.opcode == 0x83) bytes.push_back(imm);
            else if (form.group >= 0) {
                bytes.push_back(rhs & 255);
                bytes.push_back(rhs >> 8);
            }
            const auto trap = pc + bytes.size();
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc});
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
            Registers start{.rip=pc, .rsp=stack, .rax=lhs, .rdi=rhs,
                            .rsi=0x123456789abc0000ULL | rhs, .rdx=0xfedcba9876540000ULL | lhs,
                            .r8=0xaabbccddeeff0000ULL | lhs, .r9=0x9988776655440000ULL | rhs};
            cases.push_back({form.name, start, trap});
            pc += 16;
        }
    }
    unsigned sequence = 0;
    for (const auto& [name, start, trap] : cases) {
        const auto a = ref->create(start), b = trial->create(start);
        auto compare = [&](uint64_t site) {
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            const auto x = ref->run(a, 64, deadline);
            const auto y = trial->run(b, 64, deadline);
            if (x.reason != Reason::service || x.state.rip != site + 1 || state(x) != state(y)) {
                std::fprintf(stderr, "%s pc=%llx site=%llx ref_rcx=%llx trial_rcx=%llx\n",
                             name, start.rip, site, x.state.rcx, y.state.rcx);
                throw std::runtime_error("word state mismatch");
            }
        };
        std::fprintf(stderr, "WORD_CASE %u %s\n", sequence, name);
        trial->profile_frame(sequence++);
        compare(trap);
        trial->profile_frame(sequence++);
        compare(trap + 3);
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
