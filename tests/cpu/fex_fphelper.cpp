#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <optional>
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
    auto probe = [&](const char* name, std::vector<uint8_t> op, uint64_t d, uint64_t a, uint64_t b,
                     unsigned helpers, bool reject = false, bool fault = false,
                     std::optional<uint32_t> expected = {}) {
        const auto pc = code + 64 * (seq / 2);
        const auto addr = fault ? end - 6 : data + 257;
        const uint32_t mode = reject ? 0x3fa0 :
                              std::string_view(name) == "div_sib" ? 0x1f80 : expected ? 0x1f9f : 0x1fa0;
        State initial{{{d,11,12,13}, {a,21,22,23}, {b,31,32,33}, {mode}}};
        std::vector<uint8_t> bytes{
            0x0f,0xae,0x57,96,
            0xc5,0xfe,0x6f,0x07,
            0xc5,0xfe,0x6f,0x4f,32,
            0xc5,0xfe,0x6f,0x57,64,
            0xcc,
        };
        const auto entry = pc + bytes.size();
        bytes.insert(bytes.end(), {0x83,0xc0,1,0xeb,0x02,0xcc,0xcc}); // flags, linked successor
        const auto first = pc + bytes.size();
        bytes.insert(bytes.end(), op.begin(), op.end());
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {
            0xcc,0x9c,0x5a,
            0xc5,0xfe,0x7f,0x07,
            0xc5,0xfe,0x7f,0x4f,32,
            0xc5,0xfe,0x7f,0x57,64,
            0x0f,0xae,0x5f,96,0xcc,
        });
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(pc, bytes);
            cpu->write(data, std::bit_cast<Bytes>(initial));
            auto operands = std::bit_cast<std::array<uint8_t,16>>(std::array<uint64_t,2>{a,b});
            cpu->write(addr, std::span(operands).first(fault ? 4 : 16));
        }
        for (unsigned cut : {0, 1, 2}) {
            if (cut && helpers < 2) continue;
            Registers regs{.rip=pc, .rsp=data + 2048, .rax=0xffffffff, .rdi=data, .rsi=addr};
            const auto x = ref->create(regs), y = trial->create(regs);
            auto compare = [&](unsigned n, uint64_t stop = 0) {
                const auto deadline = std::chrono::steady_clock::now() + 3s;
                auto left = ref->run(x, n, deadline, stop), right = trial->run(y, n, deadline, stop);
                if (state(left) != state(right)) throw std::runtime_error("helper exit mismatch");
                return left;
            };
            auto setup = compare(64);
            if (setup.reason != Reason::service || setup.state.rip != entry) throw std::runtime_error("setup");
            if (cut) {
                auto pause = cut == 1 ? compare(3) : compare(64, first + 4);
                if (pause.reason != (cut == 1 ? Reason::budget : Reason::stopped) ||
                    pause.state.rip != first + 4) throw std::runtime_error("helper boundary");
            } else {
                std::fprintf(stderr, "FPHELPER_CASE %u %s %u %u\n", seq, name, helpers, unsigned(reject || fault));
                trial->profile_frame(seq++);
            }
            auto result = compare(64);
            if (!cut) trial->profile_frame(seq++);
            if (std::string_view(name) == "mul_mode") {
                // Corrected VMULSS rejects non-default rounding before retirement.
                if (result.reason != Reason::fault || result.detail != "unsupported_vmulss" ||
                    result.state.rip != first || result.state.rax || result.fault_address)
                    throw std::runtime_error("VMULSS rounding rejection");
                for (auto* cpu : {ref.get(), trial.get()}) {
                    Bytes observed{};
                    cpu->read(data, observed);
                    if (observed != std::bit_cast<Bytes>(initial))
                        throw std::runtime_error("VMULSS fault changed memory");
                    // Resume at the observer without re-executing the rejected operation.
                    cpu->write(first, std::vector<uint8_t>(op.size(), 0x90));
                }
                result = compare(64);
            }
            if (fault) {
                if (result.reason != Reason::fault || result.state.rip != first + 4 ||
                    result.fault_address != end + 2) throw std::runtime_error("helper memory fault");
                if (std::string_view(name) != "div_fault") continue;
                // Retry only the faulting second divide. The committed numerator
                // is now +inf. A fresh -1 divisor must produce -inf, including
                // after a lazy vector import or deferred RAM miss snapshot.
                for (auto* cpu : {ref.get(), trial.get()}) {
                    cpu->map(end, 4096, 6);
                    cpu->write(end + 2, std::array<uint8_t,4>{0,0,0x80,0xbf});
                }
                result = compare(64);
            }
            if (result.reason != Reason::service || result.trap_pc != trap || result.state.rax)
                throw std::runtime_error("helper service");
            auto saved = compare(64);
            if (saved.reason != Reason::service || saved.state.rip != pc + bytes.size())
                throw std::runtime_error("helper observer");
            Bytes left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            if (left != right) throw std::runtime_error("helper lanes or MXCSR");
            if (std::string_view(name) == "mul_mode" && left != std::bit_cast<Bytes>(initial))
                throw std::runtime_error("VMULSS fault changed lanes or MXCSR");
            if (std::string_view(name) == "packed_pd" || std::string_view(name) == "packed_then_sd") {
                // In units of the smallest subnormal, vvvv + rm gives
                // {0 + 1, 21 + 31}. The second helper divides low 1 by 1.
                auto want = initial;
                const bool divide = std::string_view(name) == "packed_then_sd";
                want[0] = {divide ? 0x3ff0000000000000ULL : 1ULL, 52, 0, 0};
                want[3][0] |= 2; // denormal operand
                if (left != std::bit_cast<Bytes>(want))
                    throw std::runtime_error("unexpected VEX double result, merge lanes or MXCSR");
            }
            if (expected) {
                auto want = initial;
                want[0][0] = (d & 0xffffffff00000000ULL) | *expected;
                if (left != std::bit_cast<Bytes>(want))
                    throw std::runtime_error("unexpected SSE divide result, retained lanes or MXCSR");
            }
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(data, std::bit_cast<Bytes>(initial));
        }
    };
    constexpr uint64_t one = 0x3f800000, tiny = 1, huge = 0x7f7fffff;
    probe("alias", {0xc5,0xf2,0x58,0xc2, 0xc5,0xfa,0x59,0xc2}, one,0x7f800123,0xffc22222,2);
    probe("overflow", {0xc5,0xf2,0x59,0xc2}, one,huge,huge,1);
    probe("denormal", {0xc5,0xf2,0x59,0xc2}, one,tiny,0x3f000000,1);
    probe("divide", {0xc5,0xf2,0x5e,0xc2}, one,0x60000000,one,1);
    for (uint8_t op : {0xa9,0xab,0xad,0xaf}) {
        probe("fma32", {0xc4,0xe2,0x71,op,0xc2}, huge,0x40000000,one,1);
        probe("fma64", {0xc4,0xe2,0xf1,op,0xc2}, 0x7ff0000000001234,0x3ff0000000000000,0xfff8000000004567,1);
    }
    const std::vector<uint8_t> pair{0xc5,0xf2,0x58,0x06, 0xc5,0xf2,0x59,0x46,8};
    probe("two_reads", pair, one,0x600000,0x10000000,2);
    probe("fault", pair, one,0x600000,0x10000000,1,false,true);
    probe("legacy", {0xc5,0xf2,0x5c,0xc2}, one,0xff812345,tiny,1);
    probe("packed", {0xc5,0xf0,0x59,0x06}, one,tiny,one,1);
    probe("packed_pd", {0xc5,0xf1,0x58,0xc2}, 0x3ff0000000000000,0,1,1);
    probe("packed_then_sd", {0xc5,0xf1,0x58,0xc2, 0xc5,0xfb,0x5e,0xc2},
          0x3ff0000000000000,0,1,2);
    probe("sub_nan", {0xc5,0xf2,0x5c,0xc2}, one,one,0x7f800123,1);
    probe("mul_mode", {0xc4,0xe1,0x72,0x59,0xc2}, one,one,tiny,0,true);
    // Check exact SoftFloat results with clear precision and other sticky flags
    // set. A different vvvv must not change the destructive SSE numerator.
    struct Division { uint32_t numerator, divisor, result; };
    constexpr uint32_t inf = 0x7f800000, neg = 0x80000000, indefinite = 0xffc00000;
    constexpr Division divisions[]{
        {one,0,inf}, {one,neg,neg|inf}, {neg|one,neg,inf}, {neg|tiny,0,neg|inf},
        {0,0,indefinite}, {neg,0,indefinite}, {neg,neg,indefinite},
        {inf,neg|inf,indefinite}, {neg|inf,neg|inf,indefinite},
        {neg|inf,neg,inf}, {inf,neg|one,neg|inf}, {neg|one,inf,neg}, {neg,neg|inf,0},
        {0xff801123,one,0xffc01123}, {one,0x7f801234,0x7fc01234},
        {0x7fbfffff,0xffc00001,0xffc00001}, {0x7fc00001,0xffbfffff,0x7fc00001},
        {0x7f800111,0xff800222,0xffc00222}, {0xffc00222,0x7fc00111,0xffc00222},
        {0xff801234,0x7f801234,0x7fc01234}, {0x7fc01234,0xffc01234,0x7fc01234},
        {0x7fc13579,neg,0x7fc13579}, {inf,0xffc02468,0xffc02468},
        {huge,tiny,inf}, {tiny,tiny,one}, {neg|tiny,0x40000000,neg},
        {0x00800000,0x40000000,0x00400000},
    };
    for (auto [num, den, result] : divisions) {
        const uint64_t dest = 0x1234567800000000ULL | num;
        probe("div_base", {0xc5,0xf2,0x5e,0x06}, dest,den,one,1,false,false,result);
        probe("div_sib", {0xc4,0xe1,0x72,0x5e,0x44,0x26,0}, dest,den,one,1,false,false,result);
        probe("div_alias", {0xc5,0xfa,0x5e,0x86,0,0,0,0}, dest,den,one,1,false,false,result);
    }
    // A second guard must use its own capture. A fault before that guard
    // must never consume the previous zero divisor or charge another helper.
    const std::vector<uint8_t> div_pair{0xc5,0xf2,0x5e,0x06, 0xc5,0xfa,0x5e,0x46,8};
    probe("div_pair", div_pair, one,0,inf,2,false,false,indefinite);
    probe("div_fault", div_pair, one,0,inf,1,false,true,neg|inf);
    probe("mode", {0xc5,0xf2,0x5e,0x06}, one,0,one,0,true);
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
