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
constexpr uint64_t code = 0x190000, data = code + 16384, end = data + 4096;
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
        cpu->map(code, 16384, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    uint64_t pc = code;
    auto probe = [&](unsigned form, const char* kind, uint64_t input, uint64_t lhs = 0) {
        // 0..15 are SS then SD predicates, 16 is SD->SS, 17..32
        // are four families of integer conversions (width x source).
        const unsigned index = form < 17 ? 0 : form - 17;
        const bool mask = form < 16, narrow = form == 16;
        const bool memory = index & 1, wide = index & 2;
        const bool to_fp = form >= 17 && index / 4 == 0;
        const bool fp64 = form >= 8 && index / 4 != 2;
        const bool high = (mask && (form & 1)) || wide;
        const uint8_t prefix = high ? 0x7e : 0xfe;
        const unsigned width = (to_fp ? wide : fp64) ? 8 : 4;
        const bool fault = std::string_view(kind) == "fault";
        const uint64_t address = fault ? end - width + 1 : data + 257;
        const uint64_t mode = std::string_view(kind) == "mode" ? 0x3f80 : 0x1f84;
        State seed{{{lhs,2,3,4}, {11,12,13,14}, {input,22,23,24}, {mode}}};
        if (!fp64) {
            seed[0][0] |= 0x7f80000100000000ULL;
            seed[2][0] |= 0x7f80000100000000ULL;
        }
        std::vector<uint8_t> bytes{
            0x0f,0xae,0x57,96,
            0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,32,
            0xc5,prefix,0x6f,0x57,64,
            0xcc,
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), {0x83,0xc0,1}); // CF, AF, PF, ZF
        // XMM0/XMM8 as destination, XMM1/XMM9 as vvvv when used.
        // Read XMM2/XMM10, EDX/R9, or [RSI]. Integer destination ECX/R8.
        if (high) bytes.insert(bytes.end(), {0xc4, uint8_t(memory ? 0x61 : 0x41)});
        else bytes.push_back(0xc5);
        const unsigned merge = (mask || narrow || to_fp) ? (high ? 9 : 1) : 0;
        bytes.push_back((!high || wide ? 128 : 0) | ((15 - merge) << 3) | (fp64 ? 3 : 2));
        bytes.push_back(mask ? 0xc2 : narrow ? 0x5a : to_fp ? 0x2a : index / 4 == 1 ? 0x2c : 0x2d);
        const unsigned rm = memory ? 6 : high && to_fp ? 0xc1 : 0xc2;
        bytes.push_back(rm | (high || mask || narrow || to_fp ? 0 : 8));
        if (mask) bytes.push_back(form & 7);
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {
            0xcc,0x9c,0x5a,
            0xc5,prefix,0x7f,0x07,
            0xc5,prefix,0x7f,0x4f,32,
            0xc5,prefix,0x7f,0x57,64,
            0x0f,0xae,0x5f,96,0xcc,
        });
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, bytes);
            cpu->write(data, std::bit_cast<Bytes>(seed));
            if (memory && !fault) {
                auto raw = std::bit_cast<std::array<uint8_t,8>>(input);
                cpu->write(address, std::span(raw).first(width));
            }
        }
        const Registers regs{.rip=pc, .rsp=data + 2048, .rax=0xffffffff, .rdi=data, .rsi=address,
                             .rdx=input, .rcx=UINT64_MAX, .r8=UINT64_MAX, .r9=input};
        const auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&] {
            auto x = ref->run(a, 64, std::chrono::steady_clock::now() + 3s);
            auto y = trial->run(b, 64, std::chrono::steady_clock::now() + 3s);
            if (state(x) != state(y)) throw std::runtime_error("scalar exit mismatch");
            return x;
        };
        auto setup = compare();
        if (setup.reason != Reason::service || setup.state.rip != entry) throw std::runtime_error("setup");
        std::fprintf(stderr, "FPQUEUE_CASE %u %u %s\n", seq, form, kind);
        trial->profile_frame(seq++);
        auto result = compare();
        trial->profile_frame(seq++);
        if (fault) {
            if (result.reason != Reason::fault || result.state.rip != entry + 3 || result.state.rax ||
                result.state.rcx != regs.rcx || result.state.r8 != regs.r8 || !result.fault_address)
                throw std::runtime_error("scalar fault");
        } else {
            if (result.reason != Reason::service || result.trap_pc != trap || result.state.rax)
                throw std::runtime_error("scalar service");
            auto saved = compare();
            if (saved.reason != Reason::service || saved.state.rip != pc + bytes.size()) throw std::runtime_error("flags");
            Bytes left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            if (left != right) throw std::runtime_error("scalar lanes or MXCSR mismatch");
        }
        pc += 64;
    };
    for (unsigned form = 0; form < 16; ++form) {
        const auto one = form >= 8 ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const auto sign = form >= 8 ? 1ULL << 63 : 1ULL << 31;
        probe(form, "native", one, sign | one);
        probe(form, "native", sign | one, one);
        probe(form, "native", sign, 0);
        probe(form, "unsafe", one, 1);
        probe(form, "unsafe", form >= 8 ? 0x7ff0000000000001ULL : 0x7f800001ULL, one);
        probe(form, "mode", one, one);
    }
    for (auto value : {0ULL, 1ULL << 63, 0x3810000000000000ULL, 0x47efffffe0000000ULL,
                       0xbff0000010000000ULL, 0x3ff0000030000000ULL})
        probe(16, "native", value, UINT64_MAX);
    for (auto value : {1ULL, 0x380fffffffffffffULL, 0x47efffffe0000001ULL, 0x7ff0000000000000ULL, 0x7ff8123456789000ULL})
        probe(16, "unsafe", value);
    probe(16, "mode", 0x3ff0000000000000ULL);
    for (unsigned form = 17; form < 33; ++form) {
        const bool single = (form - 17) / 4 == 2;
        probe(form, "native", single ? 0xc0600000 : 0xc00c000000000000ULL);
        probe(form, "native", single ? 0x40200000 : 0x4004000000000000ULL);
        probe(form, "native", single ? 0x7f800001 : 0x7ff0000000000001ULL);
        probe(form, "native", single ? 0x7f7fffff : 0x7fefffffffffffffULL);
        probe(form, "mode", single ? 0x40200000 : 0x4004000000000000ULL);
        if ((form - 17) & 1) probe(form, "fault", 0);
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
