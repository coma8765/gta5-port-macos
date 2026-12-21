#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <span>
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
constexpr Lanes low{0x80007fff,0x00ff0100,0xffffffff,0x807f0001};
constexpr Lanes high{0x12345678,0x007f807f,0x00a5ffff,0x00010100};
constexpr std::array<Lanes,2> rhs{{{0xffff7fff,0x00ff0101,0x00000001,0x7f80ffff},
                                   {0x80000000,0x007f8080,0x00a50003,0xffff0001}}};
struct Form { uint8_t opcode, width; };
constexpr Form forms[] = {
    {0xfd,16},{0xfd,32}, {0xdb,16},{0xdb,32}, {0xeb,16},{0xeb,32}, {0x75,16},{0x75,32},
    {0x64,16},{0x64,32}, {0x66,16},{0x66,32}, {0x6c,16},{0x6c,32}, {0x67,16},{0x67,32},
    {0xd4,32},{0xfe,32},{0xfa,32},{0x65,16},
};
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    std::array<bool,2 * std::size(forms)> installed{};
    auto probe = [&](unsigned form, bool alias, uint64_t address) {
        const auto [opcode, width] = forms[form];
        const unsigned slot = 2 * form + alias;
        const uint8_t prefix = alias ? 0x7e : 0xfe;
        const auto pc = code + slot * 64;
        State seed{{alias ? low : high, alias ? high : low, low, high, {0x7fa5}}};
        std::vector<uint8_t> bytes{
            0x0f,0xae,0x57,64,             // ldmxcsr [rdi+64]
            0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,32,
            0xcc,
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), {0x83,0xc0,1}); // add eax,1 sets CF, PF, AF and ZF
        // xmm/ymm0, xmm/ymm1, [rsi] or xmm/ymm8, xmm/ymm8, [rsi+rcx*2-8].
        const auto ctrl = uint8_t((alias ? 0x39 : 0xf1) | (width == 32 ? 4 : 0));
        if (alias) bytes.insert(bytes.end(), {0xc5,ctrl,opcode,0x44,0x4e,0xf8});
        else bytes.insert(bytes.end(), {0xc5,ctrl,opcode,0x06});
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {
            0xcc,0x9c,0x5a,              // int3, pushfq, pop rdx
            0xc5,prefix,0x7f,0x07,
            0xc5,prefix,0x7f,0x4f,32,
            0x0f,0xae,0x5f,64,0xcc,       // stmxcsr, int3
        });
        const bool fault = address > end - width;
        for (auto* cpu : {ref.get(), trial.get()}) {
            if (!installed[slot]) cpu->write(pc, bytes);
            cpu->write(data, std::bit_cast<Bytes>(seed));
            if (!fault) {
                const auto source = std::bit_cast<std::array<uint8_t,32>>(rhs);
                cpu->write(address, std::span(source).first(width));
            }
        }
        installed[slot] = true;
        const Registers regs{.rip=pc, .rsp=data + 2048, .rax=0xffffffff, .rdi=data, .rsi=address, .rcx=4};
        const auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&] {
            auto x = ref->run(a, 64, std::chrono::steady_clock::now() + 3s);
            auto y = trial->run(b, 64, std::chrono::steady_clock::now() + 3s);
            if (state(x) != state(y)) throw std::runtime_error("packed memory state mismatch");
            return x;
        };
        auto setup = compare();
        if (setup.reason != Reason::service || setup.state.rip != entry) throw std::runtime_error("setup");
        std::fprintf(stderr, "PACKQUEUE_CASE %u %u %u %u %u\n", seq, opcode, width, unsigned(alias), unsigned(fault));
        trial->profile_frame(seq++);
        auto result = compare();
        trial->profile_frame(seq++);
        if (fault) {
            if (result.reason != Reason::fault || result.state.rip != entry + 3 || result.state.rax)
                throw std::runtime_error("packed memory fault");
            return;
        }
        if (result.reason != Reason::service || result.trap_pc != trap || result.state.rax)
            throw std::runtime_error("packed memory exit");
        auto saved = compare();
        if (saved.reason != Reason::service || saved.state.rip != pc + bytes.size()) throw std::runtime_error("flags");
        Bytes left{}, right{};
        ref->read(data, left);
        trial->read(data, right);
        if (left != right) throw std::runtime_error("packed memory differential");
        const auto saved_state = std::bit_cast<State>(right);
        if (width == 16 && saved_state[1] != Lanes{}) throw std::runtime_error("upper lanes");
        if (saved_state[2] != low || saved_state[3] != high || saved_state[4] != seed[4])
            throw std::runtime_error("source or MXCSR clobbered");
    };
    for (unsigned form = 0; form < std::size(forms); ++form) {
        const auto last = end - forms[form].width;
        probe(form, false, data + 257);
        probe(form, true, last);
        probe(form, true, last + 1);
    }
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
