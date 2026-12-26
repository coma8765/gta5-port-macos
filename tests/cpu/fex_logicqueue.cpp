#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using State = std::array<uint64_t, 13>;
using Bytes = std::array<uint8_t, sizeof(State)>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp,
                    r.rax, r.rdi, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.r11, r.rbp, r.fs);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned frame = 0;
    // Each pair covers PS and PD. XOR register forms are already native.
    constexpr uint8_t ops[]{0x54,0x54,0x55,0x55,0x56,0x56,0x57,0x54};
    for (unsigned form = 0; form < 16; ++form) {
        const unsigned group = form / 2;
        const auto op = ops[group];
        const bool wide = group == 7, mem = group == 6 || (group & 1 && !wide);
        for (unsigned variant = 0; variant < 3; ++variant) {
            const bool high = variant != 0, alias = variant == 2 && !mem, fault = variant == 2 && mem;
            const auto pc = code + 64 * (3 * form + variant);
            const auto addr = high ? end - 16 + fault : data + 257;
            const uint8_t prefix = high ? 0x7e : 0xfe;
            std::vector<uint8_t> program{
                0x0f,0xae,0x57,96, 0x83,0xc0,1, // ldmxcsr and add eax,1
                0xc5,prefix,0x6f,0x07, 0xc5,prefix,0x6f,0x4f,32, 0xc5,prefix,0x6f,0x57,64,
                0xcc,
            };
            const auto entry = pc + program.size();
            // dst 0/8, vvvv 1/9, rhs 2/10 or the old destination.
            const unsigned control = (high ? 0x30 : 0xf0) | (wide ? 4 : 0) | (form & 1);
            if (high) program.insert(program.end(), {0xc4,uint8_t(mem ? 0x61 : 0x41)});
            else program.push_back(0xc5);
            program.insert(program.end(), {uint8_t(control),op});
            if (mem && high) program.insert(program.end(), {0x44,0x4e,0xf8}); // [rsi+rcx*2-8]
            else program.push_back(mem ? 0x06 : alias ? 0xc0 : 0xc2);
            const auto trap = pc + program.size();
            program.insert(program.end(), {
                0xcc,0x9c,0x5a, // service, pushfq, pop rdx
                0xc5,prefix,0x7f,0x07, 0xc5,prefix,0x7f,0x4f,32, 0xc5,prefix,0x7f,0x57,64,
                0x0f,0xae,0x5f,100,0xcc,
            });
            // Include NaN payloads, sign bits and denormals. None should
            // trigger FP guards or change MXCSR, even with FTZ and DAZ.
            State seed{
                0x7f80000180000000,0xfff0000000000001,0x123456789abcdef0,0xaaaaaaaa55555555,
                0xaaaaaaaaaaaaaaaa,0x3333333333333333,0x5555555555555555,0xffff0000ffff0000,
                0xc001feffffffffff,0x00ff55aa01234567,0xffffeeee11113333,0xdeadbeefcafebabe,
                high ? 0xffe5u : 0x1f80u,
            };
            const auto bytes = std::bit_cast<Bytes>(seed);
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->write(pc, program);
                cpu->write(data, bytes);
                if (mem && !fault) cpu->write(addr, std::span(bytes).subspan(64,16));
            }
            const Registers start{.rip=pc, .rsp=data+2048, .rax=0x7fffffff, .rdi=data, .rsi=addr, .rcx=4};
            const auto a = ref->create(start), b = trial->create(start);
            const auto label = "logic " + std::to_string(form) + "/" + std::to_string(variant);
            auto compare = [&] {
                auto deadline = std::chrono::steady_clock::now() + 3s;
                auto x = ref->run(a,64,deadline), y = trial->run(b,64,deadline);
                if (state(x) != state(y)) throw std::runtime_error(label + " exit");
                return x;
            };
            auto before = compare();
            if (before.reason != Reason::service || before.state.rip != entry)
                throw std::runtime_error(label + " setup");
            trial->profile_frame(frame++);
            auto sample = compare();
            trial->profile_frame(frame++);
            if (fault) {
                if (sample.reason != Reason::fault || sample.state.rip != entry)
                    throw std::runtime_error(label + " fault");
                continue;
            }
            if (sample.reason != Reason::service || sample.trap_pc != trap ||
                compare().reason != Reason::service) throw std::runtime_error(label + " service");
            Bytes left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            if (left != right) throw std::runtime_error(label + " Unicorn differential");
            // All VEX forms read vvvv. XMM results clear the high half.
            if (!wide) seed[2] = seed[3] = 0;
            for (unsigned i = 0; i < (wide ? 4u : 2u); ++i) {
                const auto lhs = seed[4 + i], rhs = seed[(alias ? 0 : 8) + i];
                switch (op) {
                case 0x54: seed[i] = lhs & rhs; break;
                case 0x55: seed[i] = ~lhs & rhs; break;
                case 0x56: seed[i] = lhs | rhs; break;
                case 0x57: seed[i] = lhs ^ rhs; break;
                }
            }
            seed[12] |= seed[12] << 32;
            if (std::bit_cast<State>(right) != seed) throw std::runtime_error(label + " bits or MXCSR");
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
