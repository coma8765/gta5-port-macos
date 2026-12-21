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
    unsigned width = 1;
};
constexpr Form forms[]{
    {"mov-88",0x88}, {"mov-8a",0x8a}, {"mov-b0-b7",0xb0},
    {"or-80",0x80,1}, {"and-80",0x80,4}, {"xor-80",0x80,6},
    {"test8",0xf6,0}, {"test16",0xf7,0,2}, {"test32",0xf7,0,4}, {"test64",0xf7,0,8},
};
struct Encoding { uint8_t rex, reg, rm; uint32_t imm; };
constexpr Encoding inputs[]{
    {0,4,0,0x80000000}, // AH and AL. TEST64 needs the sign-extended mask.
    {0,7,1,0xffffffff},
    {0,1,2,0x8001},
    {0,0,3,0x7f},
    {0,6,4,0x80},       // DH and AH
    {0,7,5,0xff},
    {0,4,6,0x55},
    {0,5,7,0x8000},
    {0x40,7,4,0x10},    // DIL and SPL
    {0x40,6,5,0x80},
    {0x40,5,6,0x81},
    {0x40,4,7,0x7f},
    {0x45,1,0,0x01},    // R9B and R8B
    {0x45,0,1,0x800000ff},
};

void emit(std::vector<uint8_t>& bytes, Form form, Encoding input) {
    auto [rex, reg, rm, imm] = input;
    if (form.width == 2) bytes.push_back(0x66);
    if (form.width == 8) rex |= 0x48;
    if (rex) bytes.push_back(rex);
    if (form.opcode == 0xb0) {
        bytes.insert(bytes.end(), {uint8_t(0xb0 + rm), uint8_t(imm)});
        return;
    }
    const auto field = form.group < 0 ? reg : form.group;
    bytes.insert(bytes.end(), {form.opcode, uint8_t(0xc0 | (field << 3) | rm)});
    if (form.group >= 0) {
        const unsigned size = form.width == 8 ? 4 : form.width;
        for (unsigned i = 0; i < size; ++i) bytes.push_back(uint8_t(imm >> (8 * i)));
    }
}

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
        for (auto input : inputs) {
            const unsigned offset = bytes.size();
            // Seed BH from RSI and set AF and CF via CMP R11D,EDI (0 - 1).
            bytes.insert(bytes.end(), {0x48,0x89,0xf3, 0x41,0x39,0xfb});
            emit(bytes, form, input);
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
                        .rax=0x9122334455667f80, .rdi=0x7766554433221101,
                        .rsi=0xabcdef98765401ff, .rdx=0x5432109876540101,
                        .rcx=0x9876543290abff55, .r8=0x2233445566778800, .r9=0x8877665544332201,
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
