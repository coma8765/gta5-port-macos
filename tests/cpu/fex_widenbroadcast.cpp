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
    auto probe = [&](unsigned form, const char* kind, uint32_t bits, uint32_t mode, uint64_t address = data + 257) {
        const bool high = form == 1 || form == 3;
        const bool broadcast = form >= 2;
        const uint8_t prefix = high ? 0x7e : 0xfe;
        State seed{{{1,2,3,4}, {11,12,13,14}, {21,22,23,24}, {mode}}};
        // A signaling NaN above the consumed float must not trigger fallback.
        if (!broadcast) seed[high ? 0 : 2][0] = 0x7f80000100000000ULL | bits;
        std::vector<uint8_t> bytes{
            0x0f,0xae,0x57,96,
            0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,32,
            0xc5,prefix,0x6f,0x57,64,
            0xcc,
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), {0x83,0xc0,1}); // seed CF, AF, PF, ZF
        switch (form) {
        case 0: bytes.insert(bytes.end(), {0xc5,0xf2,0x5a,0xc2}); break; // xmm0,xmm1,xmm2
        case 1: bytes.insert(bytes.end(), {0xc4,0x41,0x32,0x5a,0xc0}); break; // xmm8,xmm9,xmm8
        case 2: { // VPBROADCASTD xmm0,[rip+disp32]
            bytes.insert(bytes.end(), {0xc4,0xe2,0x79,0x58,0x05});
            const uint32_t disp = address - (pc + bytes.size() + 4);
            for (unsigned i = 0; i < 4; ++i) bytes.push_back(disp >> (8 * i));
            break;
        }
        case 3: // VPBROADCASTD xmm8,[r8+r9*2-8]
            bytes.insert(bytes.end(), {0xc4,0x02,0x79,0x58,0x44,0x48,0xf8});
            break;
        }
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {
            0xcc,0x9c,0x5a, // observe flags outside the profile
            0xc5,prefix,0x7f,0x07,
            0xc5,prefix,0x7f,0x4f,32,
            0xc5,prefix,0x7f,0x57,64,
            0x0f,0xae,0x5f,96,0xcc,
        });
        const bool fault = address > end - 4;
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, bytes);
            cpu->write(data, std::bit_cast<Bytes>(seed));
            if (broadcast && !fault) cpu->write(address, std::bit_cast<std::array<uint8_t,4>>(bits));
        }
        const Registers regs{.rip=pc, .rsp=data + 2048, .rax=0xffffffff, .rdi=data, .r8=address, .r9=4};
        const auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&] {
            auto x = ref->run(a, 64, std::chrono::steady_clock::now() + 3s);
            auto y = trial->run(b, 64, std::chrono::steady_clock::now() + 3s);
            if (state(x) != state(y)) throw std::runtime_error("widen/broadcast guest state");
            return x;
        };
        auto setup = compare();
        if (setup.reason != Reason::service || setup.state.rip != entry) throw std::runtime_error("setup");
        std::fprintf(stderr, "WIDENB_CASE %u %u %s\n", seq, form, kind);
        trial->profile_frame(seq++);
        auto result = compare();
        trial->profile_frame(seq++);
        if (fault) {
            if (result.reason != Reason::fault || result.state.rip != entry + 3 || result.state.rax ||
                result.fault_address != address) throw std::runtime_error("broadcast fault");
        } else {
            if (result.reason != Reason::service || result.trap_pc != trap || result.state.rax)
                throw std::runtime_error("widen/broadcast service");
            auto saved = compare();
            if (saved.reason != Reason::service || saved.state.rip != pc + bytes.size()) throw std::runtime_error("flags");
            Bytes left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            if (left != right) throw std::runtime_error("widen/broadcast differential");
            if (broadcast) {
                const auto pair = (uint64_t(bits) << 32) | bits;
                seed[0] = {pair,pair,0,0};
            } else if (std::string_view(kind) == "native") {
                seed[0][0] = std::bit_cast<uint64_t>(double(std::bit_cast<float>(bits)));
            } else {
                seed[0][0] = std::bit_cast<State>(left)[0][0];
            }
            if (std::bit_cast<State>(right) != seed) throw std::runtime_error("lanes or MXCSR");
        }
        pc += 64;
    };
    for (unsigned form : {0,1}) {
        for (auto bits : {0u,0x80000000u,0x00800000u,0xbf800001u,0x7f7fffffu})
            probe(form, "native", bits, 0x1f84);
        probe(form, "mode", 0x3f800000, 0x3f80);
        for (auto bits : {1u,0x80000001u,0x7f800000u,0xff800000u,0x7f800001u,0xffc12345u})
            probe(form, "unsafe", bits, 0x1f80);
    }
    for (unsigned form : {2,3}) {
        probe(form, "native", 0x7f800001, 0x3f84);
        probe(form, "native", 0x99887766, 0x1f80, end - 4);
        probe(form, "fault", 0, 0x1f80, end - 3);
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
