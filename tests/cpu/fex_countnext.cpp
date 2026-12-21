#include "ps5/cpu.hpp"

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, stack = code + 8192;
constexpr uint64_t seed = 0xdeadbeef12345678;
using Bytes = std::vector<uint8_t>;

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
    struct Case { std::string name, kind; Registers input; uint64_t trap; };
    std::vector<Case> cases;
    auto probe = [&](std::string name, const char* kind, const Bytes& op, Registers input) {
        const auto pc = code + 32 * cases.size();
        Bytes program{0x83,0xc2,1}; // Seed OF/SF/AF/PF and expose accidental replay.
        program.insert(program.end(), op.begin(), op.end());
        input.rip = pc;
        input.rsp = stack;
        input.rdx = 0x7fffffff;
        cases.push_back({name, kind, input, pc + program.size()});
        program.insert(program.end(), {0xcc,0x9c,0x59,0xcc}); // PUSHFQ/POP RCX after measurement
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, program);
    };

    struct Scan { const char* name; uint8_t opcode; bool count; };
    constexpr Scan scans[]{
        {"BSF",0xbc,false}, {"BSR",0xbd,false}, {"TZCNT",0xbc,true},
        {"LZCNT",0xbd,true}, {"POPCNT",0xb8,true},
    };
    for (auto [mnemonic, opcode, count] : scans) {
        for (unsigned bits : {16,32,64}) {
            if (!count && bits != 16) continue;
            const auto name = std::string(mnemonic) + std::to_string(bits);
            const auto sign = 1ULL << (bits - 1);
            const auto garbage = ~(sign | (sign - 1));
            auto op = [&](uint8_t rm, bool extended = false) {
                Bytes bytes;
                if (bits == 16) bytes.push_back(0x66);
                if (count) bytes.push_back(0xf3);
                if (bits == 64 || extended)
                    bytes.push_back(0x40 | (bits == 64 ? 8 : 0) | (extended ? 5 : 0));
                bytes.insert(bytes.end(), {0x0f,opcode,rm});
                return bytes;
            };
            probe(name, "zero", op(0xc1), {.rax=seed, .rcx=garbage});
            probe(name, "one", op(0xc1), {.rax=seed, .rcx=garbage | 1});
            probe(name, "alias", op(0xc0), {.rax=garbage | sign | 0x110});
            probe(name, "extended", op(0xc8,true), {.r8=garbage | sign, .r9=seed});
            probe(name, "full", op(0xc1), {.rax=seed, .rcx=~0ULL});
        }
    }

    for (unsigned pp : {2,3}) {
        for (unsigned bits : {32,64}) {
            const auto name = std::string(pp == 2 ? "PEXT" : "PDEP") + std::to_string(bits);
            auto op = [&](uint8_t rm, bool extended = false) {
                // RSI supplies data. RCX supplies the mask, or R8 for R9 destination.
                const auto ctrl = static_cast<uint8_t>((bits == 64 ? 0x80 : 0) | (9 << 3) | pp);
                return Bytes{0xc4, static_cast<uint8_t>(extended ? 0x42 : 0xe2), ctrl, 0xf5, rm};
            };
            const auto zero = bits == 32 ? 0xffffffff00000000ULL : 0ULL;
            probe(name, "zero", op(0xc1), {.rax=seed, .rsi=seed, .rcx=zero});
            probe(name, "full", op(0xc1), {.rax=seed, .rsi=seed, .rcx=~0ULL});
            probe(name, "data-alias", op(0xf1), {.rsi=seed, .rcx=0x81000001800015a5ULL});
            probe(name, "mask-alias", op(0xc9), {.rsi=seed, .rcx=0xf0f0f0f0f0f0f0f0ULL});
            probe(name, "extended", op(0xc8,true), {.rsi=seed, .r8=0xff00000080000003ULL, .r9=seed});
        }
    }

    unsigned frame = 0;
    for (const auto& [name, kind, input, trap] : cases) {
        std::fprintf(stderr, "COUNT_CASE %u %s %s\n", frame, name.c_str(), kind.c_str());
        const auto a = ref->create(input), b = trial->create(input);
        auto compare = [&](uint64_t rip) {
            const auto limit = std::chrono::steady_clock::now() + 3s;
            const auto x = ref->run(a, 64, limit), y = trial->run(b, 64, limit);
            if (x.reason != Reason::service || x.state.rip != rip || x.state.rdx != 0x80000000 ||
                state(x) != state(y)) throw std::runtime_error(name + " " + kind + " differential at " + std::to_string(rip));
        };
        trial->profile_frame(frame++);
        compare(trap + 1);
        trial->profile_frame(frame++);
        compare(trap + 4);
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
