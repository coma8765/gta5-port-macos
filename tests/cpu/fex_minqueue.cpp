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
constexpr uint64_t code = 0x190000, data = code + 8192, end = data + 4096;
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
        cpu->map(code, 8192, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned seq = 0;
    struct Form {
        const char* name;
        uint8_t opcode, width;
    };
    constexpr Form forms[]{
        {"VMINSS", 0x5d, 4}, {"VMAXSS", 0x5f, 4},
        {"VMINSD", 0x5d, 8}, {"VMAXSD", 0x5f, 8},
    };
    auto probe = [&](Form form, const char* source, const char* kind,
                     uint64_t left, uint64_t right, uint64_t expected,
                     uint64_t address = data + 257, uint32_t mode = 0x1f84) {
        const auto pc = code + 64 * (seq / 2);
        const bool fault = std::string_view(kind) == "fault";
        const bool sib = std::string_view(source) == "sib";
        const bool memory = sib || std::string_view(source) == "mem";
        const bool alias = std::string_view(source) == "alias";
        const bool high = alias || std::string_view(source) == "high";
        const uint8_t prefix = high ? 0x7e : 0xfe;
        const uint8_t pp = form.width == 8 ? 3 : 2;
        // Nonzero YMMH and distinct unused lanes test destructive SSE semantics.
        // A signaling NaN in the ignored merge register must never trigger a guard.
        const uint64_t upper = form.width == 4 ? 0x7f80004200000000ULL : 0;
        State initial{{{upper | left,11,12,13}, {0x7ff000007f800042,22,23,24},
                       {memory ? 31 : right,32,33,34}, {mode}}};
        std::vector<uint8_t> program{
            0x0f,0xae,0x57,0x60,       // ldmxcsr [rdi+96]
            0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,0x20,
            0xc5,prefix,0x6f,0x57,0x40,
        };
        const auto entry = pc + program.size();
        program.insert(program.end(), {0x83,0xc0,1}); // set CF, PF, AF, ZF
        const auto operation = pc + program.size();
        if (high) {
            // Three-byte VEX, xmm8 with xmm9 as vvvv and xmm10 or xmm8 as r/m.
            program.insert(program.end(), {0xc4,0x41,uint8_t(0x30 | pp),form.opcode,uint8_t(alias ? 0xc0 : 0xc2)});
        } else {
            // xmm0,xmm1,xmm2 or [rsi]. SIB addresses [rsi+rdx*2-8].
            program.insert(program.end(), {0xc5,uint8_t(0xf0 | pp),form.opcode,uint8_t(sib ? 0x44 : memory ? 0x06 : 0xc2)});
            if (sib) program.insert(program.end(), {0x56,0xf8});
        }
        const auto trap = pc + program.size();
        program.insert(program.end(), {
            0xcc,0x9f,                 // int3, lahf
            0xc5,prefix,0x7f,0x07,
            0xc5,prefix,0x7f,0x4f,0x20,
            0xc5,prefix,0x7f,0x57,0x40,
            0x0f,0xae,0x5f,0x60,0xcc,  // stmxcsr, int3
        });
        if (program.size() > 64 || pc + 64 > data) throw std::runtime_error("min/max code bounds");
        const Registers regs{.rip=pc, .rax=0xffffffff, .rdi=data, .rsi=address, .rdx=4,
                             .rcx=0xabcdef1234567890};
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, program);
            cpu->write(data, std::bit_cast<Bytes>(initial));
            if (memory && !fault) {
                auto bytes = std::bit_cast<std::array<uint8_t,sizeof(right)>>(right);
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
        std::fprintf(stderr, "MINQUEUE_CASE %u %s %s %s\n", seq, form.name,
                     source, kind);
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
                auto wanted = initial;
                const auto actual = std::bit_cast<State>(output);
                if (std::string_view(kind) == "unsafe") {
                    // Use the pinned helper's exact payload on exceptional input.
                    const auto bits = std::bit_cast<State>(reference)[0][0];
                    expected = form.width == 4 ? uint32_t(bits) : bits;
                }
                wanted[0][0] = upper | expected;
                if (actual != wanted) throw std::runtime_error("min/max value, upper lanes or MXCSR");
            }
        }
    };

    for (auto form : forms) {
        const bool wide = form.width == 8;
        const bool min = form.opcode == 0x5d;
        const uint64_t sign = 1ULL << (8 * form.width - 1);
        const uint64_t inf = wide ? 0x7ff0000000000000ULL : 0x7f800000;
        const uint64_t one = wide ? 0x3ff0000000000000ULL : 0x3f800000;
        const uint64_t neg = one | sign;
        const uint64_t smallest = 1ULL << (wide ? 52 : 23);
        for (auto src : {"reg", "mem"}) {
            probe(form, src, "native", one, neg, min ? neg : one);
            probe(form, src, "native", neg, one, min ? neg : one);
            probe(form, src, "native", 0, sign, sign);
            probe(form, src, "native", sign, 0, 0, data + 259, 0x1fbf);
            probe(form, src, "native", smallest, inf - 1, min ? smallest : inf - 1);
            probe(form, src, "native", neg, neg - 1, min ? neg : neg - 1);
            probe(form, src, "unsafe", one, 1, 0);
            probe(form, src, "unsafe", sign | 1, one, 0);
            probe(form, src, "unsafe", inf, one, 0);
            probe(form, src, "unsafe", one, inf | 0x42, 0);
            probe(form, src, "unsafe", inf | (smallest >> 1) | 23, neg, 0);
            probe(form, src, "mode", neg, one, min ? neg : one, data + 257, 0x3f80);
        }
        probe(form, "high", "native", sign, 0, 0);
        probe(form, "alias", "native", neg, neg, neg);
        probe(form, "sib", "native", one, neg, min ? neg : one, end - form.width);
        probe(form, "mem", "fault", one, neg, 0, end - form.width + 1);
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
