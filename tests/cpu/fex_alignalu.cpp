#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, stack = code + 8192;
constexpr uint64_t data = 0x100004000, extent = 16384, end = data + extent;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack - 4096, 4096, 6);
        cpu->map(data, extent, 6);
    }

    unsigned seq = 0;
    uint64_t pc = code;
    for (unsigned width : {2, 4, 8}) {
        for (uint8_t op : {0x03,0x0b,0x23,0x2b,0x33,0x39,0x3b,0x85,0x81,0x83}) {
            if (width == 2 && (op == 0x0b || op >= 0x80)) continue;
            // A side exit must commit ADD exactly once, leaving the operand
            // and the following instruction to be charged at their own RIP.
            std::vector<uint8_t> bytes{0x83,0xc2,1}; // add edx,1
            if (width == 2) bytes.push_back(0x66);
            if (width == 8) bytes.push_back(0x48);
            bytes.push_back(op);
            if (op == 0x81 || op == 0x83) {
                bytes.push_back(0x3f); // cmp [rdi],negative immediate
                if (op == 0x81) bytes.insert(bytes.end(), {0x80,0xfe,0xff,0xff});
                else bytes.push_back(0x80);
            } else if (op == 0x3b) {
                bytes.insert(bytes.end(), {0x44,0x77,0xf8}); // [rdi+rsi*2-8]
            } else {
                bytes.push_back(0x07); // [rdi] and AX/EAX/RAX
            }
            const auto trap = pc + bytes.size();
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // PUSHFQ/POP RCX after profiling
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);

            auto probe = [&](const char* kind, uint64_t address, uint64_t value, bool fault = false) {
                std::fprintf(stderr, "ALU_CASE %u %02x-%u %s\n", seq, unsigned(op), width * 8, kind);
                const uint64_t begin = address - 1;
                std::array<uint8_t, 10> seed{0xa5};
                for (unsigned i = 0; i < width; ++i) seed[i + 1] = value >> (8 * i);
                seed[width + 1] = 0x5a;
                const auto count = fault ? width : width + 2;
                for (auto* cpu : {ref.get(), trial.get()})
                    cpu->write(begin, std::span<const uint8_t>(seed).first(count));
                const Registers input{.rip=pc, .rsp=stack, .rax=0x7fffffff7fff7fff,
                                      .rdi=address, .rsi=4, .rdx=15};
                const auto a = ref->create(input), b = trial->create(input);
                auto compare = [&] {
                    const auto limit = std::chrono::steady_clock::now() + 3s;
                    const auto x = ref->run(a, 64, limit), y = trial->run(b, 64, limit);
                    check(state(x) == state(y), "ALU state, flags or fault mismatch");
                    return x;
                };
                trial->profile_frame(seq++);
                const auto result = compare();
                trial->profile_frame(seq++);
                check(result.state.rdx == 16, "lost or replayed prefix");
                for (auto* cpu : {ref.get(), trial.get()}) {
                    auto copy = seed;
                    cpu->read(begin, std::span<uint8_t>(copy).first(count));
                    check(copy == seed, "read modified guest bytes");
                }
                if (fault) {
                    check(result.reason == Reason::fault && result.state.rip == pc + 3 &&
                          result.state.rax == input.rax, "imprecise fault");
                } else {
                    check(result.reason == Reason::service && result.trap_pc == trap, "missing service");
                    const auto flags = compare();
                    check(flags.reason == Reason::service && flags.trap_pc == trap + 3, "flags observer");
                }
            };
            probe("odd", data + 1, 1);
            probe("line", data + 63, ~0ULL);
            probe("edge", data + 4095 - width, 0x7fffffff7fff7fff);
            probe("aligned", data + 64, 0);
            probe("split", data + 4095, 0x8000000080008000);
            probe("fault", end - width + 1, 0, true);
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 4);
            probe("readonly", data + 3, 0xffffffffffffff80);
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
            pc += 32;
        }
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
