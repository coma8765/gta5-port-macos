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
constexpr uint64_t code = 0x190000, data = code + 12288, end = data + 4096;
using Vector = std::array<uint64_t, 4>;
using State = std::array<Vector, 4>;
using Bytes = std::array<uint8_t, sizeof(State)>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rax,
                    r.rdi, r.rsi, r.rdx, r.rcx, r.r8, r.r9);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 12288, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    struct Form {
        const char* name;
        uint8_t opcode, width;
    };
    constexpr Form forms[]{
        {"VROUNDSS", 0x0a, 4}, {"VROUNDSD", 0x0b, 8},
        {"VROUNDPS", 0x08, 16}, {"VROUNDPD", 0x09, 16},
    };
    auto probe = [&](Form form, bool memory, const char* kind, uint8_t imm,
                     Vector input, Vector answer, uint32_t mode = 0x1f84) {
        const auto pc = code + 64 * (seq / 2);
        const bool fault = std::string_view(kind) == "fault";
        const bool alias = std::string_view(kind) == "alias";
        const bool scalar = form.width < 16;
        // Even scalar round instructions use the pinned 16-byte memory path.
        const auto address = fault ? end - 15 : imm == 15 ? end - 16 : data + 257;
        State initial{{{0x123456789abcdef0,11,12,13}, {21,22,23,24},
                       {31,32,33,34}, {mode}}};
        if (!memory) {
            auto& source = initial[alias ? 0 : 2];
            source[0] = input[0];
            source[1] = input[1];
        }
        std::vector<uint8_t> program{
            0x0f,0xae,0x57,0x60,       // ldmxcsr [rdi+96]
            0xc5,0xfe,0x6f,0x07,
            0xc5,0xfe,0x6f,0x4f,0x20,
            0xc5,0xfe,0x6f,0x57,0x40,
        };
        const auto entry = pc + program.size();
        program.insert(program.end(), {0x83,0xc0,1}); // set CF, PF, AF, ZF
        const auto operation = pc + program.size();
        // Scalar vvvv names xmm1. Pinned SSE preserves the old xmm0 lanes.
        program.insert(program.end(), {0xc4,0xe3,uint8_t(scalar ? 0x71 : 0x79),form.opcode,
                                       uint8_t(memory ? 0x06 : alias ? 0xc0 : 0xc2),imm});
        const auto trap = pc + program.size();
        program.insert(program.end(), {
            0xcc,0x9f,                 // int3, lahf
            0xc5,0xfe,0x7f,0x07,
            0xc5,0xfe,0x7f,0x4f,0x20,
            0xc5,0xfe,0x7f,0x57,0x40,
            0x0f,0xae,0x5f,0x60,0xcc,  // stmxcsr, int3
        });
        if (program.size() > 64 || pc + 64 > data) throw std::runtime_error("round code bounds");
        const Registers regs{.rip=pc, .rax=0xffffffff, .rdi=data, .rsi=address,
                             .rcx=0xabcdef1234567890};
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, program);
            cpu->write(data, std::bit_cast<Bytes>(initial));
            if (memory && !fault) {
                auto bytes = std::bit_cast<std::array<uint8_t,sizeof(Vector)>>(input);
                cpu->write(address, std::span(bytes).first(16));
            }
        }
        auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&](unsigned budget) {
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto x = ref->run(a, budget, deadline), y = trial->run(b, budget, deadline);
            if (state(x) != state(y)) throw std::runtime_error("operation exit mismatch");
            return x;
        };
        auto setup = compare(4);
        if (setup.reason != Reason::budget || setup.state.rip != entry)
            throw std::runtime_error("operation setup");
        std::fprintf(stderr, "ROUND_CASE %u %s %s %s %u\n", seq, form.name,
                     memory ? "mem" : "reg", kind, unsigned(imm));
        trial->profile_frame(seq++);
        auto result = compare(512);
        trial->profile_frame(seq++);
        if (fault) {
            if (result.reason != Reason::fault || result.state.rip != operation ||
                result.state.rax || result.state.rcx != regs.rcx || result.fault_address != end)
                throw std::runtime_error("operation refund");
        } else {
            if (result.reason != Reason::service || result.state.rip != trap + 1 ||
                result.trap_pc != trap || result.state.rcx != regs.rcx)
                throw std::runtime_error("operation result");
            auto saved = compare(512);
            if (saved.reason != Reason::service || saved.state.rip != pc + program.size() ||
                saved.state.rax != 0x5700) throw std::runtime_error("operation flags");
            Bytes reference{};
            for (auto* cpu : {ref.get(), trial.get()}) {
                Bytes output{};
                cpu->read(data, output);
                if (cpu == ref.get()) reference = output;
                else if (output != reference) throw std::runtime_error("YMM or MXCSR differential");
                auto expected = initial;
                const auto actual = std::bit_cast<State>(output);
                // Use the reference result for exceptional lanes.
                auto low = std::string_view(kind) == "unsafe" ? std::bit_cast<State>(reference)[0] : answer;
                if (form.width == 4) expected[0][0] = (initial[0][0] & ~0xffffffffULL) | uint32_t(low[0]);
                else expected[0][0] = low[0];
                if (form.width == 16) expected[0][1] = low[1];
                if (actual != expected) throw std::runtime_error("round result, lanes or MXCSR");
            }
        }
    };

    for (const auto& form : forms) {
        const bool fp64 = form.opcode & 1;
        auto pack = [&](double a, double b, double c, double d) -> Vector {
            if (fp64) return {std::bit_cast<uint64_t>(a), std::bit_cast<uint64_t>(b)};
            auto single = [](double x) -> uint64_t { return std::bit_cast<uint32_t>(float(x)); };
            return {single(a) | (single(b) << 32), single(c) | (single(d) << 32)};
        };
        auto input = pack(-1.5, 2.5, -0.25, 1.25);
        // Signaling NaNs outside the consumed scalar lane are irrelevant.
        if (form.width == 4) input[0] = uint32_t(input[0]) | 0x7f80004200000000ULL;
        if (form.width < 16) input[1] = 0x7ff0000000000042;
        const Vector rounded[]{
            pack(-2, 2, -0.0, 1), pack(-2, 2, -1, 1),
            pack(-1, 3, -0.0, 2), pack(-1, 2, -0.0, 1),
        };
        for (bool memory : {false, true}) {
            for (uint8_t imm = 0; imm < 16; ++imm) {
                const auto direction = (imm & 4) ? 0 : imm & 3;
                probe(form, memory, "native", imm, input, rounded[direction], (imm & 8) ? 0x1fbf : 0x1f84);
            }
            auto zeros = pack(-0.0, 0.0, -0.0, 0.0);
            probe(form, memory, "zero", 0, zeros, zeros);
            probe(form, memory, "mode", 4, input, rounded[2], 0x5f80);
            for (auto bits : {1ULL, fp64 ? 0x7ff0000000000000ULL : 0x7f800000ULL,
                              fp64 ? 0x7ff0000000000042ULL : 0x7f800042ULL,
                              fp64 ? 0xfff8000000001234ULL : 0xffc01234ULL}) {
                auto bad = input;
                if (form.width == 16 && !fp64) bad[1] = (bits << 32) | uint32_t(input[1]);
                else bad[form.width == 16] = bits;
                probe(form, memory, "unsafe", 8, bad, {});
            }
        }
        probe(form, false, "alias", 3, input, rounded[3]);
        probe(form, true, "fault", 0, input, {});
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
