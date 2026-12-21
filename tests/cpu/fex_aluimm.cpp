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
    for (unsigned opcode : {0x80, 0x81, 0x83}) {
        for (unsigned width : {1, 2, 4, 8}) {
            if ((opcode == 0x80) != (width == 1)) continue;
            for (unsigned group = 0; group < 8; ++group) {
                for (unsigned form : {0, 1, 2}) {
                    // [rdi+rsi*2-8], R11B/W/D/Q, AH.
                    if (form == 1 && width != 2 && group != 2 && group != 3) continue;
                    if (form == 2 && (width != 1 || (group != 2 && group != 3))) continue;
                    const bool mem = form == 0;
                    // CMP ecx,1 supplies both incoming carry states.
                    std::vector<uint8_t> bytes{0x83,0xf9,1};
                    if (width == 2) bytes.push_back(0x66);
                    if (width == 8 || form == 1)
                        bytes.push_back(0x40 | (width == 8 ? 8 : 0) | (form == 1));
                    bytes.push_back(opcode);
                    bytes.push_back((group << 3) | (mem ? 0x44 : form == 1 ? 0xc3 : 0xc4));
                    if (mem) bytes.insert(bytes.end(), {0x77,0xf8});
                    const auto imm = opcode != 0x81 ? 1 : width == 2 ? 2 : 4;
                    // Negative immediate. ADC/SBB exercise the carry around -1.
                    for (int i = 0; i < imm; ++i)
                        bytes.push_back(group == 2 || group == 3 ? 0xff : i == imm - 1 ? 0x80 : 0x11);
                    const uint64_t trap = pc + bytes.size();
                    bytes.insert(bytes.end(), {0xcc,0x9c,0x5a,0xcc}); // observe PUSHFQ outside profile
                    for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
                    auto probe = [&](const char* kind, uint64_t value, uint64_t address, bool carry,
                                     bool readonly = false, bool missing = false) {
                        const auto start = missing ? end - 16 : address - 1;
                        std::array<uint8_t,16> seed{};
                        seed.fill(0xa5);
                        for (unsigned i = 0; i < width; ++i) seed[i + 1] = value >> (i * 8);
                        for (auto* cpu : {ref.get(), trial.get()}) {
                            cpu->write(start, seed);
                            if (readonly) cpu->protect_data(data, extent, 4);
                        }
                        const Registers input{.rip=pc, .rsp=stack, .rax=0x1122334455660077ULL | ((value & 255) << 8),
                                              .rdi=address, .r11=value, .rsi=4, .rcx=carry ? 0ULL : 1ULL};
                        auto a = ref->create(input), b = trial->create(input);
                        auto compare = [&] {
                            auto x = ref->run(a, 64, std::chrono::steady_clock::now() + 3s);
                            auto y = trial->run(b, 64, std::chrono::steady_clock::now() + 3s);
                            check(state(x) == state(y), "ALU immediate state, flags or fault mismatch");
                            return x;
                        };
                        std::fprintf(stderr, "IMM_CASE %u %x %u %u %u %s\n", seq, opcode, width, group, form, kind);
                        trial->profile_frame(seq++);
                        auto result = compare();
                        trial->profile_frame(seq++);
                        const bool fault = missing || (readonly && group != 7);
                        if (fault) {
                            check(result.reason == Reason::fault && result.state.rip == pc + 3, "imprecise fault");
                        } else {
                            check(result.reason == Reason::service && result.trap_pc == trap, "ALU not retired");
                            check(compare().trap_pc == trap + 3, "flag observer not retired");
                        }
                        decltype(seed) left{}, right{};
                        ref->read(start, left);
                        trial->read(start, right);
                        check(left == right, "ALU memory differential");
                        if (!mem || group == 7 || fault) check(left == seed, "unexpected ALU store");
                        if (readonly) {
                            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
                        }
                    };
                    probe("aligned", 0x123456789abcdef0ULL, data + 64, false);
                    probe("carry", 0xffffffffffffffffULL, data + 63, true);
                    probe("zero", 0, data + 1, false);
                    probe("sign", 1ULL << (width * 8 - 1), data + 4096 - width, true);
                    if (mem) {
                        probe("readonly", 1, data + 1, true, true);
                        probe("missing", 0, end - width + 1, false, false, true);
                    }
                    pc += 32;
                }
            }
        }
    }
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
