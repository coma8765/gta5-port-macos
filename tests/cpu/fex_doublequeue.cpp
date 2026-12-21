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
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Vector = std::array<uint64_t,4>;
using State = std::array<Vector,4>;
using Bytes = std::array<uint8_t,sizeof(State)>;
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
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    uint64_t pc = code;
    constexpr uint8_t opcodes[]{0x58,0x59,0x5c,0x5e};
    constexpr uint64_t one = 0x3ff0000000000000, three = 0x4008000000000000, sign = 1ULL << 63;
    for (unsigned form = 0; form < 16; ++form) {
        const auto opcode = opcodes[form / 4];
        const bool high = form & 2, memory = form & 1;
        const uint8_t prefix = high ? 0x7e : 0xfe;
        std::vector<uint8_t> bytes{
            0x0f,0xae,0x57,96,
            0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,32,
            0xc5,prefix,0x6f,0x57,64,
            0xcc,
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), {0x83,0xc0,1}); // seed CF, AF, PF and ZF
        // C5 register VMULSD uses the encoded LHS. Other forms still use
        // the pinned scalar SSE helper's destructive destination.
        const bool vex_multiply = form == 4;
        // XMM8,XMM9,XMM10 or [R8+R9*4-3], XMM0,XMM1,XMM2 or [RSI].
        if (high) bytes.insert(bytes.end(), {0xc4,uint8_t(memory ? 0x01 : 0x41),0x33});
        else bytes.insert(bytes.end(), {0xc5,0xf3});
        bytes.push_back(opcode);
        if (!memory) bytes.push_back(0xc2);
        else if (high) bytes.insert(bytes.end(), {0x44,0x88,0xfd});
        else bytes.push_back(0x06);
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {
            0xcc,0x9c,0x5a, // observe EFLAGS
            0xc5,prefix,0x7f,0x07,
            0xc5,prefix,0x7f,0x4f,32,
            0xc5,prefix,0x7f,0x57,64,
            0x0f,0xae,0x5f,96,0xcc,
        });
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
        auto probe = [&](std::string_view kind, uint64_t a, uint64_t b, uint64_t address = data + 257) {
            // AVX arithmetic requires sticky precision for the native fast path.
            const uint64_t mode = vex_multiply ? (kind == "mode" ? 0x1f84 : 0x1fa4)
                                               : (kind == "mode" ? 0x3f80 : 0x1f84);
            const bool fault = kind == "fault";
            State seed{{{a,0x7ff0000000000001,3,4}, {0x7ff8000000000001,12,13,14},
                        {memory ? 1 : b,22,23,24}, {mode}}};
            if (vex_multiply) std::swap(seed[0][0], seed[1][0]);
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->write(data, std::bit_cast<Bytes>(seed));
                if (memory && !fault) cpu->write(address, std::bit_cast<std::array<uint8_t,8>>(b));
            }
            const Registers regs{.rip=pc, .rsp=data + 2048, .rax=0xffffffff, .rdi=data, .rsi=address,
                                 .r8=address - 17, .r9=5};
            const auto x = ref->create(regs), y = trial->create(regs);
            auto compare = [&] {
                auto left = ref->run(x, 64, std::chrono::steady_clock::now() + 3s);
                auto right = trial->run(y, 64, std::chrono::steady_clock::now() + 3s);
                if (state(left) != state(right)) throw std::runtime_error("double guest state");
                return left;
            };
            auto setup = compare();
            if (setup.reason != Reason::service || setup.state.rip != entry) throw std::runtime_error("setup");
            std::fprintf(stderr, "DOUBLE_CASE %u %u %s\n", seq, form, kind.data());
            trial->profile_frame(seq++);
            auto result = compare();
            trial->profile_frame(seq++);
            if (fault) {
                if (result.reason != Reason::fault || result.state.rip != entry + 3 || result.state.rax ||
                    !result.fault_address) throw std::runtime_error("double fault");
                return;
            }
            if (result.reason != Reason::service || result.trap_pc != trap || result.state.rax)
                throw std::runtime_error("double service");
            auto saved = compare();
            if (saved.reason != Reason::service || saved.state.rip != pc + bytes.size()) throw std::runtime_error("flags");
            Bytes left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            if (left != right) throw std::runtime_error("double lanes or MXCSR");
            if (vex_multiply) {
                seed[0] = {0, seed[1][1], 0, 0};
                if (kind == "unsafe") seed[3][0] |= std::bit_cast<State>(left)[3][0] & 0x3f;
            }
            seed[0][0] = std::bit_cast<State>(left)[0][0];
            if (kind == "native" && a == one && b == three) {
                constexpr uint64_t expected[]{0x4010000000000000,0x4008000000000000,0xc000000000000000,0x3fd5555555555555};
                seed[0][0] = expected[form / 4];
            }
            if (std::bit_cast<Bytes>(seed) != right) throw std::runtime_error("double result or preserved lanes");
        };
        const bool mul = opcode == 0x59, div = opcode == 0x5e;
        const uint64_t lo = uint64_t(1023 - (mul ? 511 : div ? 510 : 970)) << 52;
        const uint64_t hi = uint64_t(1023 + (mul || div ? 512 : 1023)) << 52;
        probe("native", one, three);
        probe("native", sign, one);
        probe("native", lo, div ? hi - 1 : mul ? lo : ((lo + 1) | (opcode == 0x58 ? sign : 0)));
        probe("native", hi - 1, div ? lo : (hi - 1) | (opcode == 0x5c ? sign : 0));
        probe("native", one + 1, sign | (one + 1));
        probe("mode", one, three);
        // Corrected register VMULSD still observes guest exception bits.
        const auto bounded = vex_multiply ? "unsafe" : "finite";
        probe(bounded, lo - 1, one);
        probe(bounded, one, hi);
        probe(bounded, 1, one);
        probe("unsafe", one, 0x7ff0000000000001);
        probe("unsafe", 0xfff0000000000000, one);
        if (div) {
            probe("unsafe", one, 0);
            probe("unsafe", one, sign);
        }
        if (memory) {
            probe("native", one, three, end - 8);
            probe("fault", one, three, end - 7);
            probe("fault", one, three, end);
        }
        pc += 64;
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
