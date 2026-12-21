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

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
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
    for (unsigned width : {1, 4, 8}) {
        const uint64_t sign = 1ULL << (8 * width - 1);
        struct Case {
            const char* name;
            uint8_t rex, modrm;
            uint64_t reg, other, address;
            bool readonly = false;
        };
        const Case cases[]{
            {"reg", 0, 0xc8, ~0ULL, ~0ULL, data + 8}, // RCX and RAX
            {"alias", 0, uint8_t(width == 1 ? 0xe0 : 0xc0), 0, 0x7f80, data + 8}, // AH/AL or same GPR
            {"rex", 0x45, 0xd8, 0xf, 0, data + 8}, // R11 and R8
            {"reverse", 0, 0x07, 0, sign - 1, data + 17},
            {"borrow", 0, 0x07, 0, sign, data + 31},
            {"odd", 0, 0x07, sign - 1, 0, data + 1},
            {"edge", 0, uint8_t(width == 1 ? 0x27 : 0x07), sign, 0, data + 4096 - width},
            {"sib", 0x44, 0x5c, 0, ~0ULL, data + 63}, // R11 and [RDI+RSI*2-8]
            {"readonly", 0, 0x07, ~0ULL, 1, data + 1, true},
            {"missing", 0, 0x07, 1, 0, end},
        };
        for (unsigned base : {0x10,0x12,0x18,0x1a}) {
            const uint8_t op = base + (width != 1);
            for (const auto& c : cases) {
                const bool memory = c.modrm < 0xc0;
                const bool write = memory && !(op & 2);
                const bool fault = c.address == end || (c.readonly && write);
                const auto start = c.address == end ? end - 10 : c.address - 1;
                std::array<uint8_t,10> seed{};
                seed.fill(0xa5);
                for (unsigned i = 0; i < width; ++i) seed[i + 1] = c.other >> (8 * i);
                // Produce CF via ADD and SUB to exercise both carry representations.
                const bool sub = (base & 2) != 0;
                std::vector<uint8_t> bytes{0x83, uint8_t(sub ? 0xea : 0xc2), 1};
                const uint8_t rex = c.rex | (width == 8 ? 0x48 : 0);
                if (rex) bytes.push_back(rex);
                bytes.insert(bytes.end(), {op, c.modrm});
                if (c.modrm == 0x5c) bytes.insert(bytes.end(), {0x77,0xf8});
                const auto trap = pc + bytes.size();
                bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // PUSHFQ, POP RCX outside profile
                for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);

                for (unsigned cf : {0, 1}) {
                    for (auto* cpu : {ref.get(), trial.get()}) {
                        cpu->write(start, seed);
                        if (c.readonly) cpu->protect_data(data, extent, 4);
                    }
                    const uint64_t upper = width == 8 ? 0 : 0xabcdef1200000000ULL;
                    uint64_t rax = memory ? c.reg : c.other;
                    if (c.modrm == 0x27) rax = (c.reg << 8) | 0x55;
                    const uint32_t edx = sub ? 1 - cf : cf ? UINT32_MAX : 0;
                    Registers input{.rip=pc, .rsp=stack, .rax=upper | rax, .rdi=c.address,
                                    .r11=upper | c.reg, .rsi=4, .rdx=edx, .rcx=upper | c.reg, .r8=upper | c.other};
                    auto a = ref->create(input), b = trial->create(input);
                    auto compare = [&] {
                        const auto deadline = std::chrono::steady_clock::now() + 3s;
                        auto x = ref->run(a, 64, deadline), y = trial->run(b, 64, deadline);
                        check(state(x) == state(y), "carry state, flags or fault mismatch");
                        return x;
                    };
                    std::fprintf(stderr, "CARRY_CASE %u %02x %u %s %u\n", seq, unsigned(op), width, c.name, cf);
                    trial->profile_frame(seq++);
                    auto result = compare();
                    trial->profile_frame(seq++);
                    check(result.state.rdx == (sub ? edx - 1u : edx + 1u), "prefix retirement");
                    if (fault) {
                        check(result.reason == Reason::fault && result.state.rip == pc + 3, "imprecise fault");
                    } else {
                        check(result.reason == Reason::service && result.trap_pc == trap, "missing service");
                        auto flags = compare();
                        check(flags.reason == Reason::service && flags.trap_pc == trap + 3, "flags observer");
                    }
                    decltype(seed) left{}, right{};
                    ref->read(start, left);
                    trial->read(start, right);
                    check(left == right, "carry store differential");
                    if (!write || fault) check(left == seed, "unexpected memory change");
                    if (c.readonly)
                        for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
                }
                pc += 32;
            }
        }
    }
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
