#include "ps5/cpu.hpp"

#include <chrono>
#include <stdexcept>
#include <string>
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
    {"add-00",0x00}, {"add-02",0x02}, {"or-08",0x08}, {"or-0a",0x0a},
    {"and-20",0x20}, {"and-22",0x22}, {"sub-28",0x28}, {"sub-2a",0x2a},
    {"xor-30",0x30}, {"xor-32",0x32}, {"cmp-38",0x38}, {"cmp-3a",0x3a},
    {"test-84",0x84}, {"add-80",0x80,0}, {"sub-80",0x80,5}, {"cmp-80",0x80,7},
};
struct Encoding { uint8_t rex, reg, rm, imm; };
constexpr Encoding inputs[]{
    {0,2,0,1},       // DL, AL
    {0,6,4,1},       // DH, AH (0x7f + 1)
    {0,7,5,1},       // BH, CH (0xff + 1)
    {0,4,6,0xff},    // AH, DH
    {0,0,4,0x80},    // AL, AH share RAX
    {0,4,4,0},       // AH, AH
    {0,5,7,0x7f},    // CH, BH
    {0x40,7,4,1},    // DIL, SPL
    {0x40,6,5,0x80}, // SIL, BPL
    {0x45,1,0,1},    // R9B, R8B
};

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    std::vector<uint8_t> bytes;
    struct Case { unsigned offset, trap; };
    std::vector<Case> cases;
    for (auto form : forms) {
        for (auto [rex, reg, rm, imm] : inputs) {
            const unsigned offset = bytes.size();
            // Seed BH from RSI and set AF and CF via CMP R11D,EDI (0 - 1).
            bytes.insert(bytes.end(), {0x48,0x89,0xf3, 0x41,0x39,0xfb});
            if (rex) bytes.push_back(rex);
            const auto field = form.group < 0 ? reg : form.group;
            bytes.insert(bytes.end(), {form.opcode, uint8_t(0xc0 | (field << 3) | rm)});
            if (form.group >= 0) bytes.push_back(imm);
            // Expose RBX in R11. Observe flags in a separate dispatch
            // so the PUSHFQ observer cannot hide a byte-op fallback.
            bytes.insert(bytes.end(), {0x49,0x89,0xdb});
            cases.push_back({offset, unsigned(bytes.size())});
            bytes.insert(bytes.end(), {0xcc, 0x9c,0x41,0x5b,0xcc});
        }
    }
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack, 4096, 6);
        cpu->write(code, bytes);
    }
    struct Sample { unsigned a, b, index; };
    std::vector<Sample> samples;
    auto compare = [&](Sample s, bool flags) {
        auto deadline = std::chrono::steady_clock::now() + 5s;
        const auto x = ref->run(s.a, 128, deadline), y = trial->run(s.b, 128, deadline);
        const auto rip = code + cases[s.index].trap + (flags ? 5 : 1);
        if (x.reason != Reason::service || x.state.rip != rip || state(x) != state(y))
            throw std::runtime_error(std::string(forms[s.index / std::size(inputs)].name) +
                                     (flags ? " flags " : " register ") + std::to_string(s.index % std::size(inputs)));
    };
    trial->profile_frame(0);
    for (unsigned i = 0; i < cases.size(); ++i) {
        // SPL may change, but all low-byte values leave room for PUSHFQ.
        Registers input{.rip=code + cases[i].offset, .rsp=stack + 0x8ff,
                        .rax=0x1122334455667f80, .rdi=0x7766554433221101,
                        .rsi=0xabcdef98765401ff, .rdx=0x5432109876540101,
                        .rcx=0x9876543210abff55, .r8=0x2233445566778800, .r9=0x8877665544332201,
                        .rbp=0xaabbccddeeff0080};
        samples.push_back({ref->create(input), trial->create(input), i});
        compare(samples.back(), false);
        if ((i + 1) % std::size(inputs) == 0) trial->profile_frame((i + 1) / std::size(inputs));
    }
    for (auto sample : samples) compare(sample, true);
} catch (const std::runtime_error& error) {
    if (std::string(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
