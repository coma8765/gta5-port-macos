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
constexpr uint64_t code = 0x190000, stack = code + 8192, data = 0x100020000, extent = 16384, end = data + extent;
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
        cpu->map(stack - 4096, 4096, 6);
        cpu->map(data, extent, 6);
    }
    unsigned frame = 0;
    uint64_t pc = code;
    for (unsigned group : {0, 2, 3, 4, 5, 6, 7}) {
        for (bool wide : {false, true}) {
            const unsigned width = wide ? 8 : 4;
            const uint64_t sign = 1ULL << (wide ? 63 : 31), mask = sign | (sign - 1);
            for (unsigned form : {0, 1, 2, 3}) {
                // [r8], r9, rax, rdx. DIV with rdx as divisor always faults.
                const bool mem = !form;
                if ((!mem && group < 4) || (form == 3 && group == 6)) continue;
                std::vector<uint8_t> bytes{0x83,0xf9,1}; // CMP ecx,1 seeds AF/CF or OF
                if (wide || form < 2) bytes.push_back(0x40 | (wide ? 8 : 0) | (form < 2));
                bytes.push_back(0xf7);
                bytes.push_back((group << 3) | (mem ? 0 : form == 1 ? 0xc1 : form == 2 ? 0xc0 : 0xc2));
                if (!group) bytes.insert(bytes.end(), {1,0,0,0x80});
                const auto trap = pc + bytes.size();
                bytes.insert(bytes.end(), {0xcc,0x9c,0x41,0x5b,0xcc}); // observe PUSHFQ outside profile
                for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);

                auto probe = [&](uint64_t low, uint64_t high, uint64_t operand,
                                 std::string_view kind = "native", uint64_t addr = data + 63) {
                    const bool fault = kind == "divide" || kind == "missing" || kind == "protected";
                    // Poison upper halves to detect accidental 64-bit reads.
                    const auto poison = ~mask & 0xa5a5a5a500000000ULL;
                    const Registers regs{.rip=pc, .rsp=stack, .rax=(low & mask) | poison,
                                         .rdx=(high & mask) | poison, .rcx=(frame & 2) ? 0x80000000ULL : 0,
                                         .r8=addr, .r9=(operand & mask) | poison};
                    std::array<uint8_t, 10> before{0xab,1,2,3,4,5,6,7,8,0xcd};
                    const auto value = std::bit_cast<std::array<uint8_t,8>>(operand);
                    for (unsigned i = 0; i < width; ++i) before[i+1] = value[i];
                    const auto start = addr + 9 <= end ? addr - 1 : end - 10;
                    for (auto* cpu : {ref.get(), trial.get()}) {
                        cpu->write(start, before);
                        if (kind == "protected") cpu->protect_data(data, extent, 4);
                    }
                    auto a = ref->create(regs), b = trial->create(regs);
                    auto compare = [&] {
                        const auto deadline = std::chrono::steady_clock::now() + 3s;
                        auto x = ref->run(a, 128, deadline), y = trial->run(b, 128, deadline);
                        if (state(x) != state(y)) throw std::runtime_error("F7 state or exit");
                        return x;
                    };
                    std::fprintf(stderr, "F7_CASE %u %u %u %u %s\n", frame, group, width, form, kind.data());
                    trial->profile_frame(frame++);
                    auto x = compare();
                    trial->profile_frame(frame++);
                    if (fault) {
                        if (x.reason != Reason::fault || x.state.rip != pc + 3 ||
                            x.state.rax != regs.rax || x.state.rdx != regs.rdx ||
                            (kind == "divide" && x.detail != "unsupported_interrupt"))
                            throw std::runtime_error("imprecise F7 fault");
                    } else {
                        if (x.reason != Reason::service || x.trap_pc != trap)
                            throw std::runtime_error("F7 service");
                        auto flags = compare();
                        if (flags.reason != Reason::service || flags.trap_pc != trap + 4)
                            throw std::runtime_error("F7 flags");
                    }
                    decltype(before) left{}, right{};
                    ref->read(start, left);
                    trial->read(start, right);
                    if (left != right || ((fault || group < 2 || group > 3) && left != before))
                        throw std::runtime_error("F7 memory differential");
                    if (kind == "protected")
                        for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
                };
                if (group < 6) {
                    probe(0, 0, 0);
                    probe(1, 1, mask);
                    probe(sign, sign, 2);
                    probe(mask, mask, mask);
                    probe(sign - 1, 3, sign);
                } else if (form == 2) {
                    probe(13, 0, 0);
                } else if (form == 3) {
                    probe(mask - 12, mask, 0);
                } else {
                    probe(17, 0, 3);
                    probe(sign - 1, 0, 1);
                    probe(13, 0, 0, "divide");
                    if (group == 7) {
                        probe(mask - 16, mask, 3);
                        probe(sign, mask, mask, "divide");
                        probe(17, 0, mask - 2);
                    } else {
                        probe(mask, 0, 1);
                        probe(5, 2, 2, "divide");
                    }
                    probe(7, 1, 3, wide ? "long" : "native");
                }
                if (mem) {
                    probe(19, 0, 5, "missing", end - 1);
                    if (group == 2 || group == 3) probe(0, 0, 1, "protected");
                }
                pc += 32;
            }
        }
    }
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
