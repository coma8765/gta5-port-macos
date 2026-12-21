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
    struct Case {
        const char* name;
        uint8_t rex, modrm, value;
        uint64_t address;
        bool readonly = false;
    };
    constexpr Case cases[]{
        {"alias", 0, 0xe0, 0, data + 8},            // AH and AL
        {"low", 0, 0x07, 0x80, data + 1},           // AL and [RDI]
        {"high", 0, 0x27, 1, data + 4095},          // AH at page end
        {"spl", 0x40, 0x27, 0xff, data + 63},       // same ModRM, SPL
        {"sib", 0x44, 0x5c, 0x81, data + 127},      // R11B and [RDI+RSI*2-8]
        {"readonly", 0, 0x27, 0x7f, data + 4095, true},
        {"missing", 0, 0x27, 0, end},
    };
    for (uint8_t op : {0x00,0x02,0x08,0x0a,0x20,0x22,0x28,0x2a,0x30,0x32,0x38,0x3a}) {
        for (const auto& c : cases) {
            // ADD sets AF and makes a duplicated or refunded prefix observable.
            std::vector<uint8_t> bytes{0x83,0xc2,1};
            if (c.rex) bytes.push_back(c.rex);
            bytes.insert(bytes.end(), {op, c.modrm});
            if (c.modrm == 0x5c) bytes.insert(bytes.end(), {0x77,0xf8});
            const auto trap = pc + bytes.size();
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // PUSHFQ, POP RCX after profiling

            const bool missing = c.address == end;
            const bool write = c.modrm < 0xc0 && !(op & 2) && op != 0x38;
            const bool fault = missing || (c.readonly && write);
            const auto start = missing ? end - 3 : c.address - 1;
            const std::array<uint8_t,3> seed{0xa5,c.value,0x5a};
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->write(pc, bytes);
                cpu->write(start, seed);
                if (c.readonly) cpu->protect_data(data, extent, 4);
            }
            Registers input{.rip=pc, .rsp=stack - 0x1ff, .rax=0x1122334455667f80,
                            .rdi=c.address, .r11=0xffeeddccbbaa9981, .rsi=4, .rdx=0x7fffffff};
            auto a = ref->create(input), b = trial->create(input);
            auto compare = [&] {
                const auto deadline = std::chrono::steady_clock::now() + 3s;
                auto x = ref->run(a, 64, deadline), y = trial->run(b, 64, deadline);
                check(state(x) == state(y), "byte ALU state, flags or fault mismatch");
                return x;
            };
            std::fprintf(stderr, "BYTE_CASE %u %02x %s\n", seq, unsigned(op), c.name);
            trial->profile_frame(seq++);
            auto result = compare();
            trial->profile_frame(seq++);
            check(result.state.rdx == 0x80000000, "ADD prefix count");
            if (fault) {
                check(result.reason == Reason::fault && result.state.rip == pc + 3, "imprecise fault");
            } else {
                check(result.reason == Reason::service && result.trap_pc == trap, "missing service");
                auto flags = compare();
                check(flags.reason == Reason::service && flags.trap_pc == trap + 3, "flags observer");
            }
            std::array<uint8_t,3> left{}, right{};
            ref->read(start, left);
            trial->read(start, right);
            check(left == right && left.front() == seed.front() && left.back() == seed.back(), "byte store");
            if (!write || fault) check(left == seed, "unexpected memory change");
            if (c.readonly)
                for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
            pc += 32;
        }
    }
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
