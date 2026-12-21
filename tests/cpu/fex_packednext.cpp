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
using Lanes = std::array<uint32_t,4>;
using State = std::array<Lanes,5>; // two complete YMM registers, then MXCSR
using Bytes = std::array<uint8_t,sizeof(State)>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
constexpr Lanes ties{0x3f000000,0x3fc00000,0xc0200000,0x40600000}; // 0.5, 1.5, -2.5, 3.5
constexpr Lanes rounded{0,2,0xfffffffe,4};
constexpr Lanes limits{0x4effffff,0xcf000000,0x80000000,0x00800000};
constexpr Lanes integers{0x7fffff80,0x80000000,0,0};
constexpr Lanes ones{0x3f800000,0x3f800000,0x3f800000,0x3f800000};
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    std::array<bool,3> installed{};
    auto probe = [&](unsigned form, Lanes lanes, uint32_t mode, const char* kind, uint64_t address = data + 255) {
        // C5 distinct, C4 high alias, memory VMULPS feeding in-place VCVTPS2DQ.
        const bool chain = form == 2, high = form == 1;
        const uint8_t prefix = high ? 0x7e : 0xfe;
        const auto pc = code + form * 128;
        State seed{{form == 0 ? ones : lanes, {11,12,13,14}, lanes, {21,22,23,24}, {mode}}};
        std::vector<uint8_t> bytes{
            0x0f,0xae,0x57,64,             // ldmxcsr [rdi+64]
            0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,32,
            0xcc,
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), {0x83,0xc0,1}); // add eax,1 sets CF, PF, AF and ZF
        if (chain) {
            // vmulps xmm0,xmm0,[rsi+rcx*2-8]
            bytes.insert(bytes.end(), {0xc5,0xf8,0x59,0x44,0x4e,0xf8});
        }
        if (high) bytes.insert(bytes.end(), {0xc4,0x41,0x79,0x5b,0xc0});
        else bytes.insert(bytes.end(), {0xc5,0xf9,0x5b,uint8_t(chain ? 0xc0 : 0xc1)});
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {
            0xcc,0x9c,0x5a,              // int3, pushfq, pop rdx
            0xc5,prefix,0x7f,0x07,
            0xc5,prefix,0x7f,0x4f,32,
            0x0f,0xae,0x5f,64,0xcc,       // stmxcsr, int3
        });
        const bool fault = address > end - 16;
        for (auto* cpu : {ref.get(), trial.get()}) {
            if (!installed[form]) cpu->write(pc, bytes);
            cpu->write(data, std::bit_cast<Bytes>(seed));
            if (chain && !fault) cpu->write(address, std::bit_cast<std::array<uint8_t,16>>(ones));
        }
        installed[form] = true;
        const Registers regs{.rip=pc, .rsp=data + 2048, .rax=0xffffffff, .rdi=data, .rsi=address, .rcx=4};
        const auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&] {
            auto x = ref->run(a, 64, std::chrono::steady_clock::now() + 3s);
            auto y = trial->run(b, 64, std::chrono::steady_clock::now() + 3s);
            if (state(x) != state(y)) throw std::runtime_error("packed conversion state mismatch");
            return x;
        };
        auto setup = compare();
        if (setup.reason != Reason::service || setup.state.rip != entry) throw std::runtime_error("setup");
        std::fprintf(stderr, "PACKNEXT_CASE %u %u %s\n", seq, form, kind);
        trial->profile_frame(seq++);
        auto result = compare();
        trial->profile_frame(seq++);
        if (fault) {
            if (result.reason != Reason::fault || result.state.rip != entry + 3 || result.state.rax)
                throw std::runtime_error("multiply load fault");
            return;
        }
        if (result.reason != Reason::service || result.trap_pc != trap || result.state.rax)
            throw std::runtime_error("packed conversion exit");
        auto saved = compare();
        if (saved.reason != Reason::service || saved.state.rip != pc + bytes.size()) throw std::runtime_error("flags");
        Bytes left{}, right{};
        ref->read(data, left);
        trial->read(data, right);
        if (left != right) throw std::runtime_error("packed conversion differential");
        if (chain) seed[1] = {}; // VMULPS clears YMMH before the conversion.
        if (std::string_view(kind) == "native" || std::string_view(kind) == "clear") seed[0] = lanes == limits ? integers : rounded;
        else seed[0] = std::bit_cast<State>(left)[0];
        if (std::bit_cast<State>(right) != seed) throw std::runtime_error("conversion, source, YMMH or MXCSR mismatch");
    };
    for (unsigned form : {0,1}) {
        probe(form, ties, 0x1f80, "native");
        probe(form, limits, 0x1fbf, "native");
        for (auto mode : {0x3f84,0x5f80,0x7f80,0x9f80}) probe(form, ties, mode, "mode");
        unsigned lane = 0;
        for (auto bad : {1u,0x80000001u,0x4f000000u,0xcf000001u,0x7f800000u,0xff800000u,0x7f800001u,0x7fc00001u}) {
            auto input = ties;
            input[lane++ % 4] = bad;
            probe(form, input, 0x1f84, "unsafe");
        }
    }
    probe(2, ties, 0x1fa0, "native");
    probe(2, ties, 0x1f80, "clear");
    probe(2, ties, 0x1fbf, "native", end - 16);
    probe(2, ties, 0x1f80, "fault", end - 15);
    auto large = ties;
    large[3] = 0x4f000000; // VMULPS succeeds, only VCVTPS2DQ must refund.
    probe(2, large, 0x1fa0, "unsafe");
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
