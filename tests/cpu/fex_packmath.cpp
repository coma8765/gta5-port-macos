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
    constexpr uint8_t ops[]{0x58, 0x5c, 0x59};
    for (unsigned form = 0; form < 12; ++form) {
        const bool mem = form & 1, pd = form & 2;
        const auto op = ops[form / 4];
        const auto pc = code + 128 * form;
        // Seed the destination, vvvv source and register RHS separately.
        // The second entry uses C4 and aliases the register RHS to the destination.
        constexpr uint8_t setup_bytes[]{
            0x0f,0xae,0x57,96, 0x83,0xc0,1,
            0xc5,0xfe,0x6f,0x07, 0xc5,0xfe,0x6f,0x4f,32, 0xc5,0xfe,0x6f,0x57,64,
            0xcc,
        };
        for (bool c4 : {false, true}) {
            std::vector<uint8_t> program(std::begin(setup_bytes), std::end(setup_bytes));
            if (c4) program.insert(program.end(), {0xc4,0xe1,uint8_t(0x70 | pd)});
            else program.insert(program.end(), {0xc5,uint8_t(0xf0 | pd)});
            program.insert(program.end(), {
                op,uint8_t(mem ? 0x06 : c4 ? 0xc0 : 0xc2),0xcc,
                0x9c,0x5a, // pushfq, pop rdx
                0xc5,0xfe,0x7f,0x07, 0xc5,0xfe,0x7f,0x4f,32, 0xc5,0xfe,0x7f,0x57,64,
                0x0f,0xae,0x5f,100,0xcc,
            });
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc + 64 * c4, program);
        }

        auto probe = [&](State input, uint64_t addr, bool c4 = false, uint32_t raised = 0,
                         bool check_finite = false) {
            // A signaling NaN in the unused destination must neither
            // reject the native path nor raise invalid on a VEX operation.
            if (pd && !c4) input[0] = 0x7ff0000000000001ULL;
            const auto label = "packed arithmetic " + std::to_string(frame / 2);
            const auto start = pc + 64 * c4;
            const auto entry = start + sizeof(setup_bytes);
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            auto setup = [&](Engine& cpu) {
                const auto bytes = std::bit_cast<Bytes>(input);
                cpu.write(data, bytes);
                if (mem && addr <= end - 16) cpu.write(addr, std::span(bytes).subspan(64,16));
                auto id = cpu.create({.rip=start, .rsp=data+2048, .rax=0x7fffffff, .rdi=data, .rsi=addr});
                auto before = cpu.run(id, 64, deadline);
                if (before.reason != Reason::service || before.state.rip != entry)
                    throw std::runtime_error(label + " setup");
                return id;
            };
            const auto a = setup(*ref), b = setup(*trial);
            const auto x = ref->run(a, 64, deadline);
            trial->profile_frame(frame++);
            const auto y = trial->run(b, 64, deadline);
            trial->profile_frame(frame++);
            if (state(x) != state(y)) throw std::runtime_error(label + " exit");
            if (mem && addr > end - 16) {
                if (x.reason != Reason::fault || x.state.rip != entry)
                    throw std::runtime_error(label + " page fault");
                return;
            }
            if (pd && (input[12] & ~63ULL) != 0x1f80) {
                if (x.reason != Reason::fault || x.state.rip != entry ||
                    x.detail != "unsupported_double_mxcsr")
                    throw std::runtime_error(label + " unsupported mode");
                return;
            }
            if (x.reason != Reason::service || x.trap_pc != entry + 4 + c4)
                throw std::runtime_error(label + " service");
            auto saved = ref->run(a, 64, deadline), actual = trial->run(b, 64, deadline);
            if (saved.reason != Reason::service || state(saved) != state(actual))
                throw std::runtime_error(label + " flags");
            Bytes left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            if (left != right) throw std::runtime_error(label + " lanes or MXCSR");
            const auto result = std::bit_cast<State>(right);
            // Only delegated SSE preserves YMMH. The corrected 128-bit
            // path clears it even when the high source lanes are nonzero.
            const bool corrected = (input[12] & ~63ULL) == 0x1f80;
            if (corrected && (result[2] || result[3])) throw std::runtime_error(label + " YMMH");
            for (unsigned i = corrected ? 4 : 2; i < 12; ++i)
                if (result[i] != input[i]) throw std::runtime_error(label + " preserved lanes");
            if (pd && check_finite) {
                // First lane is (1 + 2^-52) op (2^-55 or 1 + 2^-52),
                // or op 1 for the alias. The second lane is -0 op 1.
                const bool alias = c4 && !mem;
                const uint64_t low = op == 0x59 ? input[4] + !alias :
                    !alias ? input[4] : op == 0x58 ? 0x4000000000000000ULL : 0x3cb0000000000000ULL;
                const uint64_t high = op == 0x59 ? 1ULL << 63 :
                    op == 0x58 ? 0x3ff0000000000000ULL : 0xbff0000000000000ULL;
                if (result[0] != low || result[1] != high)
                    throw std::runtime_error(label + " packed double result");
            }
            if ((result[12] >> 32) != (input[12] | raised))
                throw std::runtime_error(label + " visible MXCSR");
        };

        const uint64_t one = pd ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const uint64_t infinity = pd ? 0x7ff0000000000000ULL : 0x7f800000ULL;
        auto pair = [&](uint64_t low, uint64_t high) { return pd ? low : low | (high << 32); };
        // Both packed precisions use vvvv. The distinct old destination
        // is also the register RHS for the C4 alias case.
        const auto rhs = pd && op != 0x59 ? 0x3c80000000000000ULL : one + 1;
        State input{
            one, pair(one, one), 11, 12,
            pair(one + 1, one), pair(1ULL << (pd ? 63 : 31), 0x80000000), 22, 23,
            pair(rhs, 0x33000000), pair(one, 0xbf800000), 31, 32,
            0x1fa0,
        };
        const auto addr = data + 257;
        probe(input, addr, false, 0, true);
        auto sticky = input;
        sticky[12] = 0x1fa4;
        probe(sticky, end - 16, true, 0, true);
        auto bad = input;
        bad[9] = pd ? infinity | 1 : pair(one, infinity | 1);
        probe(bad, addr, false, 1);
        bad = input;
        bad[5] = 1;
        probe(bad, addr, false, 2);
        bad = input;
        bad[8] = infinity;
        probe(bad, addr);
        bad = input;
        bad[4] = infinity - 1;
        probe(bad, addr, false, op == 0x59 ? 8 : 0);
        bad = input;
        bad[12] = 0x5f80;
        probe(bad, addr);
        bad[12] = 0x9f80;
        probe(bad, addr);
        auto clear = input;
        clear[12] = 0x1f80;
        probe(clear, addr, false, 0x20, true);
        if (mem) probe(input, end - 15);
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
