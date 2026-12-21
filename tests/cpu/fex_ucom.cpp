#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using State = std::array<uint64_t, 9>;
using Bytes = std::array<uint8_t, sizeof(State)>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp,
                    r.rax, r.rdi, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.r11, r.rbp, r.fs);
}
}

int main() {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned frame = 0;
    for (unsigned form = 0; form < 8; ++form) {
        const bool mem = form & 1, sd = form & 2;
        const unsigned width = sd ? 8 : 4;
        const auto pc = code + 64 * form;
        std::vector<uint8_t> program{
            0x0f,0xae,0x57,0x40,      // ldmxcsr [rdi+64]
            0x83,0xc0,1,              // overflow, sign, auxiliary carry and parity
            0xc5,0xfe,0x6f,0x07,      // vmovdqu ymm0,[rdi]
            0xc5,0xfe,0x6f,0x4f,0x20, // vmovdqu ymm1,[rdi+32]
        };
        const auto entry = pc + program.size();
        program.insert(program.end(), {
            0xc5,uint8_t(sd ? 0xf9 : 0xf8),uint8_t(form < 4 ? 0x2e : 0x2f),
            uint8_t(mem ? 0x06 : 0xc1),0xcc, // xmm0,[rsi] or xmm0,xmm1
            0x9c,0x5a,                       // pushfq / pop rdx
            0xc5,0xfe,0x7f,0x47,0x50,       // save both full vectors separately
            0xc5,0xfe,0x7f,0x4f,0x70,
            0x0f,0xae,0x9f,0x90,0,0,0,0xcc, // stmxcsr [rdi+144]
        });
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, program);

        auto probe = [&](uint64_t lhs, uint64_t rhs, uint32_t mode, uint64_t address) {
            const auto label = "compare probe " + std::to_string(frame / 2);
            const uint64_t high = sd ? 0 : 0xfeedface00000000;
            const State input{lhs | high,11,12,13,rhs | high,21,22,23,mode};
            auto setup = [&](Engine& cpu) {
                cpu.write(data, std::bit_cast<Bytes>(input));
                cpu.write(data + 80, Bytes{});
                if (mem && address <= end - width) {
                    const auto raw = std::bit_cast<std::array<uint8_t, 8>>(rhs);
                    cpu.write(address, std::span<const uint8_t>(raw).first(width));
                }
                auto id = cpu.create({.rip=pc, .rsp=data+2048, .rax=0x7fffffff, .rdi=data, .rsi=address});
                auto e = cpu.run(id, 4, std::chrono::steady_clock::now() + 3s);
                if (e.reason != Reason::budget || e.state.rip != entry)
                    throw std::runtime_error(label + " setup");
                return id;
            };
            const auto a = setup(*ref), b = setup(*trial);
            auto run = [](Engine& cpu, unsigned id) {
                return cpu.run(id, 128, std::chrono::steady_clock::now() + 3s);
            };
            const auto x = run(*ref, a);
            trial->profile_frame(frame++);
            const auto y = run(*trial, b);
            trial->profile_frame(frame++);
            if (state(x) != state(y)) throw std::runtime_error(label + " exit");
            if (mem && address > end - width) {
                if (x.reason != Reason::fault || x.state.rip != entry)
                    throw std::runtime_error(label + " page fault");
                return;
            }
            if (x.reason != Reason::service || x.trap_pc != entry + 4)
                throw std::runtime_error(label + " service");
            const auto saved = run(*ref, a), actual = run(*trial, b);
            if (saved.reason != Reason::service || state(saved) != state(actual))
                throw std::runtime_error(label + " flags");
            Bytes left{}, right{};
            ref->read(data + 80, left);
            trial->read(data + 80, right);
            if (left != right) throw std::runtime_error(label + " YMM or MXCSR");
        };
        const auto one = sd ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const auto sign = 1ULL << (width * 8 - 1);
        const auto inf = sd ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        const auto quiet = 1ULL << (sd ? 51 : 22);
        const auto addr = data + 257;
        probe(sign | one, one, 0x1f80, addr);
        probe(sign, 0, 0x1fa4, addr);
        probe(inf, one, 0x1f80, end - width);
        probe(one, inf | quiet | 1, 0x1f80, addr);
        probe(inf | 1, one, 0x1f80, addr);
        probe(one, 1, 0x1f80, addr);
        probe(one, one, 0x9f80, addr);
        if (mem) probe(one, 0, 0x1f80, end - width + 1);
    }
}
