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
    for (unsigned mode : {0,1,2,3,0x81,0x82,0x83}) { // BEXTR32, SHLX/SARX/SHRX32 and 64
        const unsigned width = mode & 128 ? 8 : 4;
        const auto raw = std::bit_cast<std::array<uint8_t,8>>(value);
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(data + 4096 - width, std::span(raw).first(width));
            cpu->write(data + 257, std::span(raw).first(width));
        }
        // EDI source, source alias, control alias, high registers, [RDI-112]
        // aliasing RDI, unaligned [RDI-112], and [RDI+4*RBP-112].
        for (unsigned form : {0,1,2,3,4,5,6}) {
            if (!mode && form == 6) continue; // outside bmi_step
            constexpr uint8_t modrm[]{0xc7,0xff,0xd7,0xd8,0x7f,0x47,0x44};
            const bool high = form == 3;
            const auto address = form == 4 ? data + 4096 - width : data + 257;
            std::vector<uint8_t> bytes{0x48,0x39,0xce, // CMP RSI,RCX
                0xc4, uint8_t(high ? 0x42 : 0xe2), uint8_t((high ? 0x30 : 0x68) | mode), 0xf7, modrm[form]};
            if (form == 6) bytes.push_back(0xaf);
            if (form >= 4) bytes.push_back(0x90);
            const auto trap = pc + bytes.size();
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // observe flags after the native sample
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
            auto run = [&](unsigned control, uint64_t base, unsigned budget, bool fault) {
                const uint64_t count = 0x12345678abcd0000ULL | control;
                Registers regs{.rip=pc, .rsp=data + 128, .rax=UINT64_MAX,
                    .rdi=form < 4 ? value : base + (form == 6 ? 104 : 112), .r11=UINT64_MAX,
                    .rsi=control % 3 == 0 ? 0 : control % 3 == 1 ? 1 : 1ULL << 63,
                    .rdx=count, .rcx=1, .r8=value, .r9=count, .rbp=2};
                const auto a = ref->create(regs), b = trial->create(regs);
                auto compare = [&](unsigned n, Reason reason) {
                    auto deadline = std::chrono::steady_clock::now() + 3s;
                    auto x = ref->run(a, n, deadline), y = trial->run(b, n, deadline);
                    if (x.reason != reason || state(x) != state(y)) {
                        std::fprintf(stderr, "BMI mode=%x form=%u control=%x budget=%u frame=%u rcx=%llx/%llx\n",
                                     mode, form, control, n, frame, x.state.rcx, y.state.rcx);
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
                if (x.trap_pc != trap || compare(64, Reason::service).trap_pc != trap + 3)
                    throw std::runtime_error("BMI observer PC");
            };
            if (mode) {
                for (unsigned c : {0,1,31,32,33,63,64,65,0xffff}) run(c, address, 64, false);
            } else {
                for (unsigned c : {0,0x0804,0x011f,0x0120,0x2000,0xff00,0xff1c,0xffff,0x0101})
                    run(c, address, 64, false);
            }
            if (form == 4) {
                for (unsigned cut : {1,2}) run(0x801, address, cut, false);
                for (auto bad : {denied, data + 4096}) run(0x801, bad, 64, true);
            }
            pc += 16;
        }
    }
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
