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
constexpr uint64_t code = 0x180000, data = 0x100004000, denied = data + 8192;
constexpr uint64_t value = 0x8070605087654321ULL;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
        cpu->map(denied, 4096, 2);
    }
    unsigned frame = 0;
    uint64_t pc = code;
    for (unsigned width : {4,8}) {
        const auto raw = std::bit_cast<std::array<uint8_t,8>>(value);
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(data + 4096 - width, std::span(raw).first(width));
            cpu->write(data + 257, std::span(raw).first(width));
        }
        // Direct, same register, ANDN vvvv alias, high GPRs, destination
        // aliases base, unaligned base + disp8, and [RDI+4*RBP-112].
        auto exercise = [&](unsigned form, bool rotate, unsigned amount) {
            constexpr uint8_t modrm[]{0xc7,0xff,0xd7,0xd8,0x7f,0x47,0x44};
            const bool high = form == 3;
            const auto address = form == 4 ? data + 4096 - width : data + 257;
            const unsigned ctrl = rotate ? 0x7b : high ? 0x30 : 0x68;
            std::vector<uint8_t> bytes{0x48,0x39,0xce, // CMP RSI,RCX
                0xc4, uint8_t((high ? 0x42 : 0xe2) | rotate), uint8_t(ctrl | (width == 8 ? 128 : 0)),
                uint8_t(rotate ? 0xf0 : 0xf2), modrm[form]};
            if (form == 6) bytes.push_back(0xaf);
            if (form >= 4) bytes.push_back(0x90);
            if (rotate) bytes.push_back(amount);
            const auto trap = pc + bytes.size();
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // observe flags after the native sample
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
            auto run = [&](uint64_t mask, uint64_t seed, uint64_t base, unsigned budget, bool fault) {
                Registers regs{.rip=pc, .rsp=data + 128, .rax=UINT64_MAX,
                    .rdi=form < 4 ? value : base + (form == 6 ? 104 : 112), .r11=UINT64_MAX,
                    .rsi=seed,
                    .rdx=mask, .rcx=1, .r8=value, .r9=mask, .rbp=2};
                const auto a = ref->create(regs), b = trial->create(regs);
                auto compare = [&](unsigned n, Reason reason) {
                    auto deadline = std::chrono::steady_clock::now() + 3s;
                    auto x = ref->run(a, n, deadline), y = trial->run(b, n, deadline);
                    if (x.reason != reason || state(x) != state(y)) {
                        std::fprintf(stderr, "rotate=%u width=%u form=%u amount=%u budget=%u frame=%u rcx=%llx/%llx\n",
                                     unsigned(rotate), width, form, amount, n, frame, x.state.rcx, y.state.rcx);
                        throw std::runtime_error("BMI exit or flags mismatch");
                    }
                    return x;
                };
                if (fault) {
                    auto x = compare(64, Reason::fault);
                    if (x.state.rip != pc + 3 || x.fault_address != base || x.state.rdi != regs.rdi ||
                        x.detail != (base == denied ? "read_protected" : "read_unmapped"))
                        throw std::runtime_error("BMI load committed before fault");
                    return;
                }
                if (budget <= 2) {
                    if (compare(budget, Reason::budget).state.rip != (budget == 1 ? pc + 3 : trap))
                        throw std::runtime_error("BMI budget PC");
                } else trial->profile_frame(frame++);
                auto x = compare(64, Reason::service);
                if (budget > 2) trial->profile_frame(frame++);
                uint64_t expected = value & ~mask;
                if (rotate) expected = width == 8 ? std::rotr(value, int(amount)) : std::rotr(uint32_t(value), int(amount));
                if (width == 4) expected = uint32_t(expected);
                const auto& r = x.state;
                const auto actual = (form == 1 || form == 4) ? r.rdi : form == 2 ? r.rdx : high ? r.r11 : r.rax;
                if (expected != actual || x.trap_pc != trap || compare(64, Reason::service).trap_pc != trap + 3)
                    throw std::runtime_error("BMI result or observer PC");
            };
            for (uint64_t seed : {0ULL, 1ULL << 63}) {
                if (rotate) run(0, seed, address, 64, false);
                else for (uint64_t mask : {0ULL, ~0ULL, 0x12345678abcdef01ULL, 0x8000000080000000ULL})
                    run(mask, seed, address, 64, false);
            }
            if (form == 4 && amount == 0) {
                for (unsigned cut : {1,2}) run(1, 0, address, cut, false);
                for (auto bad : {denied, data + 4096}) run(1, 0, bad, 64, true);
            }
            pc += 16;
        };
        for (unsigned form : {0,1,2,3,4,5,6}) {
            exercise(form, false, 0);
            if (form != 2)
                for (unsigned count : {0,1,31,32,63,64,255}) exercise(form, true, count);
        }
    }
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
