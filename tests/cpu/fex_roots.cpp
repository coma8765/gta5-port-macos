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
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    uint64_t pc = code;
    struct Form {
        const char* name;
        uint8_t ctrl, opcode, width;
        Vector input, expected;
    };
    constexpr Form forms[]{
        {"VSQRTSS", 0xf2, 0x51, 4, {0xff81234540000000, ~0ULL}, {0x3fb504f3}},
        {"VSQRTSD", 0xf3, 0x51, 8, {0x4000000000000000, ~0ULL}, {0x3ff6a09e667f3bcd}},
        {"VSQRTPS", 0xf8, 0x51, 16, {0x8000000040800000, 0x4110000040000000},
                                      {0x8000000040000000, 0x404000003fb504f3}},
        {"VSQRTPD", 0xf9, 0x51, 16, {0x8000000000000000, 0x4000000000000000},
                                      {0x8000000000000000, 0x3ff6a09e667f3bcd}},
        {"VCVTDQ2PS", 0xf8, 0x5b, 16, {0x8000000001000001, 0x7ffffffffffffffd},
                                       {0xcf0000004b800000, 0x4f000000c0400000}},
    };
    struct HighRegisters {
        const char* name;
        uint8_t merge, source;
    };
    auto probe = [&](const Form& form, bool memory, const char* kind, Vector input,
                     uint64_t address = data + 257, uint32_t mode = 0x1f84, HighRegisters high = {}) {
        const bool fault = std::string_view(kind) == "fault";
        State initial{{{0x123456789abcdef0,11,12,13}, {21,22,23,24},
                       {31,32,33,34}, {mode}}};
        const uint8_t prefix = high.name ? 0x7e : 0xfe;
        if (!memory) {
            auto& source = initial[high.name ? high.source - 8 : 2];
            source[0] = input[0];
            source[1] = input[1];
        }
        std::vector<uint8_t> program{
            0x0f,0xae,0x57,0x60,       // ldmxcsr [rdi+96]
            0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,0x20,
            0xc5,prefix,0x6f,0x57,0x40,
        };
        const auto entry = pc + program.size();
        program.insert(program.end(), {0x83,0xc0,1}); // set CF, PF, AF, ZF
        const auto operation = pc + program.size();
        // Pinned SSE preserves the destination lanes, ignoring VEX.vvvv.
        if (high.name) {
            // Three-byte VEX with inverted R and B both clear for xmm8..10.
            program.insert(program.end(), {0xc4,0x41,uint8_t(((15 - high.merge) << 3) | 2),
                                           form.opcode,uint8_t(0xc0 | (high.source & 7))});
        } else {
            program.insert(program.end(), {0xc5,form.ctrl,form.opcode,uint8_t(memory ? 0x06 : 0xc2)});
        }
        const auto trap = pc + program.size();
        program.insert(program.end(), {
            0xcc,0x9f,                 // int3, lahf
            0xc5,prefix,0x7f,0x07,
            0xc5,prefix,0x7f,0x4f,0x20,
            0xc5,prefix,0x7f,0x57,0x40,
            0x0f,0xae,0x5f,0x60,0xcc,  // stmxcsr, int3
        });
        if (pc + program.size() > data) throw std::runtime_error("root cases exceed code page");
        const Registers regs{.rip=pc, .rax=0xffffffff, .rdi=data, .rsi=address,
                             .rcx=0xabcdef1234567890};
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, program);
            cpu->write(data, std::bit_cast<Bytes>(initial));
            if (memory && !fault) {
                auto bytes = std::bit_cast<std::array<uint8_t,sizeof(Vector)>>(input);
                cpu->write(address, std::span(bytes).first(form.width));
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
        std::fprintf(stderr, "ROOT_CASE %u %s %s %s\n", seq, form.name,
                     high.name ? high.name : memory ? "mem" : "reg", kind);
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
                // Use the reference result for exceptional lanes and directed rounding.
                auto low = std::string_view(kind) == "native" ? form.expected : std::bit_cast<State>(reference)[0];
                if (form.width == 4) expected[0][0] = (initial[0][0] & ~0xffffffffULL) | uint32_t(low[0]);
                else expected[0][0] = low[0];
                if (form.width == 16) expected[0][1] = low[1];
                if (actual != expected) throw std::runtime_error("root result, lanes or MXCSR");
            }
        }
        pc += program.size();
    };

    for (const auto& form : forms) {
        for (bool memory : {false, true}) {
            probe(form, memory, "native", form.input);
            probe(form, memory, "mode", form.input, data + 257, 0x3f80);
            if (form.opcode != 0x51) continue;
            // Place exceptional inputs in the last consumed lane, including
            // nonzero packed lanes that a scalar-only guard would overlook.
            const bool fp64 = form.ctrl & 1;
            for (auto bits : {1ULL, fp64 ? 0xbff0000000000000ULL : 0xbf800000ULL,
                              fp64 ? 0x7ff0000000000000ULL : 0x7f800000ULL,
                              fp64 ? 0x7ff0000000000042ULL : 0x7f800042ULL,
                              fp64 ? 0xfff8000000001234ULL : 0xffc01234ULL}) {
                Vector input = form.input;
                if (form.width == 16 && !fp64) input[1] = (bits << 32) | uint32_t(input[1]);
                else input[form.width == 16] = bits;
                probe(form, memory, "unsafe", input);
            }
        }
        probe(form, true, "native", form.input, end - form.width, 0x1fbf);
        probe(form, true, "fault", form.input, end - form.width + 1);
    }

    const auto& scalar = forms[0];
    constexpr HighRegisters aliases[]{
        {"high",9,10}, {"dst_merge",8,10}, {"merge_src",10,10}, {"dst_src",9,8}, {"all",8,8},
    };
    for (auto high : aliases)
        probe(scalar, false, "native", scalar.input, 0, 0x1f84, high);
    // In-place VSQRTSS must inspect the original scalar, leave the sNaN
    // above it untouched, and preserve the sign of either zero exactly.
    constexpr HighRegisters inplace{"all",8,8};
    for (auto zero : {0u, 0x80000000u}) {
        auto form = scalar;
        form.input[0] = (form.input[0] & ~0xffffffffULL) | zero;
        form.expected[0] = zero;
        probe(form, false, "native", form.input, 0, 0x1f84, inplace);
        probe(form, true, "native", form.input, end - 4);
    }
    for (auto bits : {1u, 0xbf800000u, 0x7f800000u, 0x7f800042u, 0xffc01234u}) {
        auto input = scalar.input;
        input[0] = (input[0] & ~0xffffffffULL) | bits;
        probe(scalar, false, "unsafe", input, 0, 0x1f84, inplace);
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
