#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x100000, page = 4096, data = code + page;
using Vector = std::array<uint64_t, 4>;
using State = std::array<Vector, 4>; // YMM0..2 and saved MXCSR
using Bytes = std::array<uint8_t, sizeof(State)>;

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

void differential(bool aot) {
    auto ref = unicorn();
    auto fex = fexcore(aot);
    for (auto* cpu : {ref.get(), fex.get()}) {
        cpu->map(code, page, 5);
        cpu->map(data, page, 6);
    }

    uint64_t pc = code;
    auto memory_op = [&](const char* name, std::initializer_list<uint8_t> op, Vector dst,
                      Vector src, uint32_t mode, Vector expected = {}, unsigned offset = 0,
                         std::string_view fault = {}, uint32_t raised = 0) {
        std::vector<uint8_t> program{
            0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0,[rdi]
            0xc5,0xfe,0x6f,0x4f,0x20,  // vmovdqu ymm1,[rdi+32]
            0x0f,0xae,0x57,0x60,       // ldmxcsr [rdi+96]
        };
        const auto entry = pc + program.size();
        program.insert(program.end(), op);
        program.insert(program.end(), {
            0xc5,0xfe,0x7f,0x07,
            0xc5,0xfe,0x7f,0x4f,0x20,
            0x0f,0xae,0x5f,0x60,0xcc,
        });
        State initial{{dst, {0x3f800000, 0, 12, 13}, src, {mode}}};
        State reference{};
        for (auto* cpu : {ref.get(), fex.get()}) {
            cpu->write(pc, program);
            cpu->write(data + offset, std::bit_cast<Bytes>(initial));
            auto id = cpu->create({.rip = pc, .rdi = data + offset});
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto before = cpu->run(id, 3, deadline);
            check(before.reason == Reason::budget && before.state.rip == entry, "before arithmetic");
            auto after = cpu->run(id, 1, deadline);
            if (!fault.empty()) {
                check(after.reason == Reason::fault && after.state.rip == entry && after.detail == fault, name);
                Bytes saved{};
                cpu->read(data + offset, saved);
                check(saved == std::bit_cast<Bytes>(initial), name);
                continue;
            }
            check(after.reason == Reason::budget && after.state.rip == entry + op.size(), name);
            auto end = cpu->run(id, 4, deadline);
            check(end.reason == Reason::service && end.state.rip == pc + program.size(), "arithmetic return");
            Bytes saved;
            cpu->read(data + offset, saved);
            auto result = std::bit_cast<State>(saved);
            if (cpu == ref.get()) reference = result;
            else check(reference == result, name);
            if (expected != Vector{}) {
                auto exact = initial;
                exact[0] = expected;
                exact[3][0] |= raised;
                check(result == exact, name);
            }
        }
        pc += program.size();
    };
    const std::initializer_list<uint8_t> add{0xc5,0xf8,0x58,0x47,0x40};
    const std::initializer_list<uint8_t> mul{0xc5,0xf8,0x59,0x47,0x40};
    const Vector a{0xbf80000040000000, 0x8000000000000000}; // 2, -1, +0, -0
    const Vector b{0x3f800000c0000000, 0x80000000bf800000}; // -2, 1, -1, -0
    memory_op("VADDPS exact", add, a, b, 0x1f84, {0, 0x80000000bf800000});
    memory_op("VADDPS unaligned", add, a, b, 0x1f84, {0, 0x80000000bf800000}, 1);
    memory_op("VMULPS exact", mul, a, b, 0x1f84, {0xbf800000c0800000, 0x80000000});
    memory_op("VADDPS C4", {0xc4,0xe1,0x78,0x58,0x47,0x40}, a, b, 0x1f84, {0, 0x80000000bf800000});
    memory_op("VMULPS different lhs", {0xc5,0xf0,0x59,0x47,0x40}, a, b, 0x1f80);
    memory_op("VADDPS dirty high", add, {1ULL << 30, 0, 1, 2}, b, 0x1f80);
    memory_op("VADDPS rounding", add, a, {0x33000000}, 0x5f80);
    memory_op("VADDPS inexact", add, a, {0x33000000}, 0x1f80);
    memory_op("VADDPS sticky precision", add, a, {0x33000000}, 0x1fa0);
    memory_op("VADDPS last lane sNaN", add, a, {0, 0x7f81234500000000}, 0x1f80);
    memory_op("VMULPS infinity by zero", mul, a, {0, 0x7f800000}, 0x1f80);
    memory_op("VMULPS denormal", mul, a, {1}, 0x1f80);
    memory_op("VMULPS overflow", mul, a, {0x7f7fffff}, 0x1fa0);
    memory_op("VMULPS exact tiny", mul, {0x00800000}, {0x3f000000}, 0x1fa0);
    memory_op("VMULPS rounded tiny", mul, {0x00800001}, {0x3f000000}, 0x1fa0);

    // VEX.vvvv selects XMM1, independent of the dirty destination.
    const Vector dirty{0xbeefbeef3f800001, 0x42, 0x43, 0x44};
    memory_op("VMULSS distinct exact", {0xc5,0xf2,0x59,0x47,0x40}, dirty, {0x3f800001}, 0x1f80,
              {0x3f800001, 0, 0, 0});
    memory_op("VMULSS distinct sticky C4", {0xc4,0xe1,0x72,0x59,0x47,0x40}, dirty, {0x3f800001}, 0x1fa4,
              {0x3f800001, 0, 0, 0});
    memory_op("VMULSS inexact", {0xc5,0xfa,0x59,0x47,0x40}, dirty, {0x3f800001}, 0x1f80,
              {0xbeefbeef3f800002, 0x42, 0, 0}, 0, {}, 0x20);
    memory_op("VADDSS memory unaligned", {0xc5,0xf2,0x58,0x47,0x40}, dirty, {0x40000000}, 0x1f80,
              {0x40400000, 0, 0, 0}, 1);
    memory_op("VSUBSS distinct", {0xc5,0xf2,0x5c,0x47,0x40}, dirty, {0x40000000}, 0x1f84,
              {0xbf800000, 0, 0, 0});
    memory_op("VDIVSS destructive", {0xc5,0xf2,0x5e,0x47,0x40}, dirty, {0x40000000}, 0x1f84,
              {0xbeefbeef3f000001, 0x42, 0x43, 0x44});
    memory_op("VMULSS dirty high sNaN", {0xc5,0xf2,0x59,0x47,0x40}, dirty, {0x7f812345}, 0x1f80);
    memory_op("VMULSS dirty high rounding", {0xc5,0xf2,0x59,0x47,0x40}, dirty, {0x3f800001}, 0x5f80, {}, 0, "unsupported_vmulss");
    memory_op("VMULPS distinct", {0xc5,0xf0,0x59,0x47,0x40},
              {0xbf8000003f800001, 0x8000000000000000, 12, 13},
              {0x3f8000003f800001, 0x80000000bf800000}, 0x1f80,
              {0x3f800001, 0x8000000080000000, 0, 0});
    memory_op("VADDPS distinct high", {0xc5,0xf0,0x58,0x47,0x40},
              {a[0], a[1], 12, 13}, b, 0x1f80, {0x3f800000bf800000, 0xbf800000, 0, 0});

    auto trial = [&](const char* name, std::initializer_list<uint8_t> op, uint64_t dst, uint64_t lhs,
                     uint64_t rhs, uint64_t value, uint32_t sticky, unsigned merge = 0,
                     bool fp64 = false, bool legacy_alias = false, bool memory = false, bool pair = false,
                     uint32_t mode = 0x1f84, std::string_view fault = {}) {
        std::vector<uint8_t> program{
            0xc5,0xfe,0x6f,0x07,        // vmovdqu ymm0,[rdi]
            0xc5,0xfe,0x6f,0x4f,0x20,   // vmovdqu ymm1,[rdi+32]
            0xc5,0xfe,0x6f,0x57,0x40,   // vmovdqu ymm2,[rdi+64]
            0x0f,0xae,0x57,0x60,        // ldmxcsr [rdi+96]
        };
        const uint64_t entry = pc + program.size();
        program.insert(program.end(), op);
        program.insert(program.end(), {
            0xc5,0xfe,0x7f,0x07,        // store all three YMMs including high lanes
            0xc5,0xfe,0x7f,0x4f,0x20,
            0xc5,0xfe,0x7f,0x57,0x40,
            0x0f,0xae,0x5f,0x60,0xcc,   // stmxcsr [rdi+96], int3
        });
        State initial{{{dst, 11, 12, 13}, {lhs, 21, 22, 23}, {rhs, 31, 32, 33}, {mode}}};
        if (!fp64)
            for (uint64_t i = 0; i < 3; ++i) initial[i][0] |= (100 + i) << 32;
        if (memory && !pair) initial[0][2] = initial[0][3] = 0;
        State expected = initial;
        // A scalar memory move paired with arithmetic still preserves
        // the reference engine's upper 128 bits of the loaded register.
        if (pair) expected[2] = {rhs, 0, initial[2][2], initial[2][3]};
        if (!fp64) value |= initial[merge][0] & 0xffffffff00000000ULL;
        expected[0] = {value, initial[merge][1], 0, 0};
        expected[3][0] |= sticky;
        State reference{};
        for (auto* cpu : {ref.get(), fex.get()}) {
            cpu->write(pc, program);
            cpu->write(data, std::bit_cast<Bytes>(initial));
            auto id = cpu->create({.rip = pc, .rsp = data + 84, .rax = rhs, .rdi = data, .r9 = rhs});
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto before = cpu->run(id, 4, deadline);
            check(before.reason == Reason::budget && before.state.rip == entry, "before scalar");
            auto after = cpu->run(id, pair ? 2 : 1, deadline);
            if (!fault.empty()) {
                check(after.reason == Reason::fault && after.state.rip == entry && after.detail == fault, name);
                Bytes saved{};
                cpu->read(data, saved);
                check(saved == std::bit_cast<Bytes>(initial), name);
                continue;
            }
            check(after.reason == Reason::budget && after.state.rip == entry + op.size(), "after scalar");
            auto end = cpu->run(id, 5, deadline);
            check(end.reason == Reason::service && end.state.rip == pc + program.size(), "scalar return");
            Bytes saved;
            cpu->read(data, saved);
            auto result = std::bit_cast<State>(saved);
            // Legacy SSE conversions and divides may retain both high words
            // in the reference. Require an exact compatibility match.
            if (cpu == ref.get()) reference = result;
            else check(reference == result, name);
            if (cpu == ref.get() && legacy_alias && result[0][2] == 12 && result[0][3] == 13) {
                expected[0][2] = 12;
                expected[0][3] = 13;
            }
            check(result == expected, name);
        }
        pc += program.size();
    };
    trial("VCVTSI2SS negative dword", {0xc5,0xfa,0x2a,0x47,0x40}, 0, 0, 0xfffffffd,
          0xc0400000, 0, 0, false, false, true);
    trial("VCVTSI2SS signed minimum", {0xc5,0xfa,0x2a,0xc0}, 0, 0, 0x80000000,
          0xcf000000, 0, 0, false, false, true);
    trial("VCVTSI2SS R9D", {0xc4,0xc1,0x7a,0x2a,0xc1}, 0, 0, 0x01000002,
          0x4b800001, 0, 0, false, false, true);
    trial("VCVTSI2SS inexact fallback", {0xc5,0xfa,0x2a,0xc0}, 0, 0, 0x01000001,
          0x4b800000, 0, 0, false, false, true);
    trial("VCVTSI2SS merge fallback", {0xc5,0xf2,0x2a,0xc0}, 0, 1, 1,
          0x3f800000, 0, 0, false, true);
    trial("VSUBSS register", {0xc5,0xfa,0x5c,0xc2}, 0x40400000, 0, 0x3f800000,
          0x40000000, 0, 0, false, false, true);
    trial("VSUBSS signed zero", {0xc5,0xfa,0x5c,0xc2}, 0x80000000, 0, 0,
          0x80000000, 0, 0, false, false, true);
    trial("VSUBSS all alias", {0xc5,0xfa,0x5c,0xc0}, 0x40000000, 0, 0,
          0, 0, 0, false, false, true);
    trial("VSUBSS memory", {0xc5,0xfa,0x5c,0x47,0x40}, 0x40000000, 0, 0x40400000,
          0xbf800000, 0, 0, false, false, true);
    trial("VSUBSS unmasked invalid with exact inputs", {0xc5,0xfa,0x5c,0xc2}, 0x40400000, 0,
          0x3f800000, 0x40000000, 0, 0, false, false, true, false, 0x1f04, "unsupported_vsubss");
    // SUBSS captures both inputs before writing the aliased destination.
    trial("VSUBSS alias rhs", {0xc5,0xf2,0x5c,0xc0}, 0x40000000, 0x40400000, 0,
          0x3f800000, 0, 1);
    trial("VSUBSS dirty upper", {0xc5,0xfa,0x5c,0xc2}, 0x40400000, 0, 0x3f800000,
          0x40000000, 0);
    trial("VSUBSS sNaN", {0xc5,0xfa,0x5c,0xc2}, 0xff812345, 0, 0x7fc54321,
          0xffc12345, 1, 0, false, false, true);
    trial("VSUBSS infinite memory", {0xc5,0xfa,0x5c,0x47,0x40}, 0x7f800000, 0, 0x7f800000,
          0xffc00000, 1, 0, false, false, true);
    trial("VSUBSS inexact", {0xc5,0xfa,0x5c,0xc2}, 0x3f800000, 0, 0x33000000,
          0x3f800000, 0x20, 0, false, false, true);
    trial("VADDSS memory", {0xc5,0xfa,0x58,0x47,0x40}, 0x3f800000, 0, 0x40400000,
          0x40800000, 0, 0, false, false, true);
    // Floor right edge, XMM1 + [rsp-20]. Varying the old destination
    // must leave 152 + 16 = 168, the XMM1 merge lanes and zero YMMH intact.
    for (uint32_t old : {0u, 0x41800000u, 0x43180000u})
        trial("VADDSS stack edge", {0xc5,0xf2,0x58,0x44,0x24,0xec}, old, 0x43180000,
              0x41800000, 0x43280000, 0, 1);
    trial("VMULSS memory", {0xc5,0xfa,0x59,0x47,0x40}, 0x40000000, 0, 0x40400000,
          0x40c00000, 0, 0, false, false, true);
    trial("VDIVSS memory", {0xc5,0xfa,0x5e,0x47,0x40}, 0x40c00000, 0, 0x40400000,
          0x40000000, 0, 0, false, false, true);
    trial("VMOVSS + fused FMA213SS", {0xc5,0xfa,0x10,0x57,0x40, 0xc4,0xe2,0x71,0xa9,0xc2},
          0x3f800001, 0x3f7ffffe, 0xbf800000, 0xa8800000, 0, 0, false, false, true, true);
    trial("VMOVSD + fused FMA213SD", {0xc5,0xfb,0x10,0x57,0x40, 0xc4,0xe2,0xf1,0xa9,0xc2},
          0x4000000000000000, 0x4000000000000000, 0x4000000000000000,
          0x4018000000000000, 0, 0, true, false, true, true);
    trial("VADDSS alias rhs", {0xc5,0xf2,0x58,0xc0}, 0x3f800000, 0x40400000, 0, 0x40800000, 0, 1);
    trial("VADDSS sNaN", {0xc5,0xf2,0x58,0xc2}, 0, 0xff812345, 0x7fc54321, 0xffc12345, 1, 1);
    trial("VADDSS denormal", {0xc5,0xf2,0x58,0xc2}, 0, 1, 2, 3, 2, 1);
    trial("VMULSD alias rhs", {0xc5,0xf3,0x59,0xc0}, std::bit_cast<uint64_t>(30.5),
          std::bit_cast<uint64_t>(2.0), 0, std::bit_cast<uint64_t>(61.0), 0, 1, true);
    trial("VMULSD negative zero", {0xc5,0xf3,0x59,0xc2}, 0, 0, std::bit_cast<uint64_t>(-2.0),
          std::bit_cast<uint64_t>(-0.0), 0, 1, true);
    trial("VMULSS alias lhs", {0xc5,0xfa,0x59,0xc2}, 0, 0, 0xc0000000, 0x80000000, 0);
    // Intel SDM vol. 1 §4.9.2 gives NaNs priority over a denormal in either source.
    // A signaling NaN sets invalid. Previously raised MXCSR flags remain sticky.
    trial("VMULSS denormal then qNaN", {0xc5,0xf2,0x59,0xc2}, 0, 1, 0xffc54321, 0xffc54321, 0, 1);
    trial("VMULSS qNaN then denormal", {0xc5,0xf2,0x59,0xc2}, 0, 0xffc54321, 1, 0xffc54321, 0, 1);
    trial("VMULSS sNaN then denormal", {0xc5,0xf2,0x59,0xc2}, 0, 0xff812345, 1, 0xffc12345, 1, 1);
    trial("VMULSS qNaN preserves sticky DE", {0xc5,0xf2,0x59,0xc2}, 0, 1, 0xffc54321,
          0xffc54321, 0, 1, false, false, false, false, 0x1f86);
    trial("VMULSS denormal times one", {0xc5,0xf2,0x59,0xc2}, 0, 1, 0x3f800000, 1, 2, 1);
    trial("VMULSS qNaN then sNaN", {0xc5,0xf2,0x59,0xc2}, 0, 0x7fc13579, 0xff812345, 0x7fc13579, 1, 1);
    trial("VMULSS infinity times zero", {0xc5,0xf2,0x59,0xc2}, 0, 0x7f800000, 0, 0xffc00000, 1, 1);
    trial("VMOVSS + VMULSS denormal then sNaN", {0xc5,0xfa,0x10,0x57,0x40, 0xc5,0xf2,0x59,0xc2},
          0, 1, 0xff812345, 0xffc12345, 1, 1, false, false, true, true);
    trial("VMULSS overflow", {0xc5,0xf2,0x59,0xc2}, 0, 0x7f7fffff, 0x40000000, 0x7f800000, 0x28, 1);
    trial("VMULSS underflow", {0xc5,0xf2,0x59,0xc2}, 0, 0x00800001, 0x3f000000, 0x00400000, 0x30, 1);
    trial("VDIVSS alias lhs", {0xc5,0xfa,0x5e,0xc2}, 0x40c00000, 0, 0x40400000, 0x40000000, 0, 0, false, true);
    trial("VDIVSS alias rhs", {0xc5,0xf2,0x5e,0xc0}, 0x40400000, 0x3f800000, 0, 0x3eaaaaab, 0x20, 1);
    trial("FMA213SS fused", {0xc4,0xe2,0x71,0xa9,0xc2}, 0x3f800001, 0x3f7ffffe, 0xbf800000, 0xa8800000, 0);
    trial("FMA213SS alias rhs", {0xc4,0xe2,0x71,0xa9,0xc0}, 0x40000000, 0x40400000, 0, 0x41000000, 0);
    trial("FMA213SD all alias", {0xc4,0xe2,0xf9,0xa9,0xc0},
          0x4000000000000000, 0, 0, 0x4018000000000000, 0, 0, true);
    trial("FMA213SD invalid", {0xc4,0xe2,0xf1,0xa9,0xc2},
          0, 0x7ff0000000000000, 0, 0xfff8000000000000, 1, 0, true);
}
}

int main() try {
    differential(false);
    differential(true);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
