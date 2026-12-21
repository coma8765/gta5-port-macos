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
        uint8_t opcode, pp;
        int low, high;
    };
    // Exclusive upper exponents. Exercise both sides of each boundary.
    constexpr Form forms[]{
        {"VADDSS",0x58,2,-103,127}, {"VSUBSS",0x5c,2,-103,127},
        {"VMULSS",0x59,2,-63,64}, {"VDIVSS",0x5e,2,-62,64},
        {"VFMADD213SS",0xa9,1,-40,63},
        {"VADDPS",0x58,0,-103,127}, {"VADDPD",0x58,1,-970,1023},
        {"VSUBPS",0x5c,0,-103,127}, {"VSUBPD",0x5c,1,-970,1023},
        {"VMULPS",0x59,0,-63,64}, {"VMULPD",0x59,1,-511,512},
    };
    auto probe = [&](const Form& form, bool memory, const char* kind, uint64_t left, uint64_t right) {
        const bool fused = form.opcode == 0xa9;
        const bool packed = !fused && form.pp != 2;
        const bool pd = packed && form.pp;
        // Only m32 VDIVSS still delegates to destructive SSE.
        const bool corrected = !(memory && form.opcode == 0x5e);
        const unsigned width = packed ? 16 : 4;
        const bool fault = std::string_view(kind) == "fault";
        const auto address = fault ? end - width + 1 : data + 257;
        const uint32_t mode = corrected && std::string_view(kind) != "clear" ? 0x1fa4 : 0x1f84;
        auto lanes = [&](uint64_t bits) -> Vector {
            // Boundary value in the last packed lane, ordinary lanes elsewhere.
            if (pd) return {0x3ff0000000000000, bits};
            if (packed) return {0x3f8000003f800000, (bits << 32) | 0x3f800000};
            return {bits, 0};
        };
        auto a0 = lanes(left), b0 = lanes(right);
        State initial{{{a0[0],a0[1],12,13}, {0xff812345,22,23,24}, {31,32,33,34}, {mode}}};
        if (!packed) {
            initial[0][0] |= 11ULL << 32;
            initial[0][1] = 10;
        }
        if (packed) {
            initial[1][0] = a0[0];
            initial[1][1] = a0[1];
            // The old destination is neither a guard input nor a source.
            if (pd) initial[0][1] = 0x7ff0000000000001ULL;
        }
        if (corrected && !packed) initial[1][0] = (21ULL << 32) | (fused ? right : left);
        if (!memory) initial[2] = {fused ? 0 : b0[0],b0[1],33,34};
        if (corrected && !packed && !memory && form.opcode != 0x5e) {
            // Unused upper lanes must never participate in a scalar guard.
            for (unsigned i = 0; i < 3; ++i)
                initial[i][0] = 0x7f80004200000000ULL | uint32_t(initial[i][0]);
            if (fused && std::string_view(kind) == "addend")
                initial[2][0] |= 1; // Only the third operand is subnormal.
        }
        const auto pc = code + (seq / 2) * 64;
        std::vector<uint8_t> program{
            0x0f,0xae,0x57,0x60,       // ldmxcsr [rdi+96]
            0xc5,0xfe,0x6f,0x07,
            0xc5,0xfe,0x6f,0x4f,0x20,
            0xc5,0xfe,0x6f,0x57,0x40,
        };
        const auto entry = pc + program.size();
        program.insert(program.end(), {0x83,0xc0,1}); // set CF, PF, AF, ZF
        const auto operation = pc + program.size();
        if (fused) program.insert(program.end(), {0xc4,0xe2,0x71,0xa9,0xc2});
        else program.insert(program.end(), {0xc5,uint8_t(0xf0 | form.pp),form.opcode,uint8_t(memory ? 0x06 : 0xc2)});
        const auto trap = pc + program.size();
        program.insert(program.end(), {
            0xcc,0x9f,                 // int3, lahf
            0xc5,0xfe,0x7f,0x07,
            0xc5,0xfe,0x7f,0x4f,0x20,
            0xc5,0xfe,0x7f,0x57,0x40,
            0x0f,0xae,0x5f,0x60,0xcc,  // stmxcsr, int3
        });
        const Registers regs{.rip=pc, .rax=0xffffffff, .rdi=data, .rsi=address,
                             .rcx=0xabcdef1234567890};
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, program);
            cpu->write(data, std::bit_cast<Bytes>(initial));
            if (memory && !fault) {
                auto bytes = std::bit_cast<std::array<uint8_t,sizeof(Vector)>>(b0);
                cpu->write(address, std::span(bytes).first(width));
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
        std::fprintf(stderr, "FPGUARD_CASE %u %s %s %s\n", seq, form.name, memory ? "mem" : "reg", kind);
        trial->profile_frame(seq++);
        auto result = compare(512);
        trial->profile_frame(seq++);
        if (corrected && form.opcode == 0x5e && std::string_view(kind) == "nan") {
            if (result.reason != Reason::fault || result.detail != "unsupported_vdivss" ||
                result.state.rip != operation || result.state.rax)
                throw std::runtime_error("corrected divide fault");
        } else if (fault) {
            // The checked vector reader reports the failed operand's base.
            // Unicorn's delegated SSE reads report the first unmapped byte.
            const auto failed_address = corrected ? address : end;
            if (result.reason != Reason::fault || result.state.rip != operation ||
                result.state.rax || result.state.rcx != regs.rcx || result.fault_address != failed_address)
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
                auto actual = std::bit_cast<State>(output);
                if (actual[1] != initial[1] || actual[2] != initial[2])
                    throw std::runtime_error("FP source clobbered");
                if (pd && (actual[0][2] || actual[0][3]))
                    throw std::runtime_error("packed double YMMH not cleared");
                if (std::string_view(kind) == "native") {
                    auto expected = initial;
                    if (corrected) {
                        if (!fused) expected[0] = initial[1];
                        expected[0][2] = expected[0][3] = 0;
                    }
                    if (packed) {
                        expected[0][0] = actual[0][0];
                        expected[0][1] = actual[0][1];
                    } else {
                        expected[0][0] = (expected[0][0] & ~0xffffffffULL) | uint32_t(actual[0][0]);
                    }
                    if (actual != expected) throw std::runtime_error("FP merge lanes or MXCSR");
                }
            }
        }
    };
    for (const auto& form : forms) {
        const bool pd = form.pp == 1 && form.opcode != 0xa9;
        auto power = [&](int exponent) { return uint64_t(exponent + (pd ? 1023 : 127)) << (pd ? 52 : 23); };
        const auto lo = power(form.low), hi = power(form.high), one = power(0);
        for (bool memory : {false, true}) {
            if (memory && form.opcode == 0xa9) continue;
            if (form.opcode == 0xa9) probe(form, false, "addend", one, one);
            const bool div = form.opcode == 0x5e;
            const bool sub = form.opcode == 0x5c;
            probe(form, memory, "native", lo, div ? hi - 1 : sub ? lo + 1 : lo);
            probe(form, memory, "native", hi - 1, div ? lo : hi - 1);
            probe(form, memory, "low", one, lo - 1);
            probe(form, memory, "high", hi, one);
            probe(form, memory, "nan", one, pd ? 0x7ff0000000000042 : 0x7f800042);
            if (memory) probe(form, true, "fault", lo, one);
            if (pd || (!memory && ((form.pp == 2 && !sub) || form.opcode == 0xa9)))
                probe(form, memory, "clear", lo, one);
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
