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
    for (unsigned group : {0,1}) { // ROL, ROR
        for (unsigned width : {1,2,4,8}) {
            const unsigned bits = width * 8;
            for (unsigned form : {0,1,2,3}) {
                // [RDI+2*RSI-8], R11B/W, CL/CX, AH. Wide registers
                // are outside this batch.
                if ((form && width > 2) || (form == 3 && width != 1)) continue;
                const bool mem = form == 0;
                auto install = [&](unsigned base, unsigned immediate) {
                    std::vector<uint8_t> bytes{0x4d,0x39,0xc8}; // CMP r8,r9
                    if (width == 2) bytes.push_back(0x66);
                    if (form == 1) bytes.push_back(0x41);
                    if (width == 8) bytes.push_back(0x48);
                    bytes.push_back(base + (width != 1));
                    bytes.push_back((group << 3) | (mem ? 0x44 : form == 1 ? 0xc3 : form == 2 ? 0xc1 : 0xc4));
                    if (mem) bytes.insert(bytes.end(), {0x77,0xf8});
                    if (base == 0xc0) bytes.push_back(immediate);
                    const auto trap = pc + bytes.size();
                    bytes.insert(bytes.end(), {0xcc,0x9c,0x5a,0xcc});
                    for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
                    return trap;
                };
                auto probe = [&](uint64_t trap, unsigned count, unsigned budget = 64,
                                 bool readonly = false, bool missing = false, bool split = false) {
                    const auto address = missing ? end : split ? data + 4095 :
                                         count & 1 ? data + 257 : data + 4096 - width;
                    const auto start = missing ? end - 16 : address - 1;
                    const uint64_t value = (count & 2) ? 0x7123456745684511ULL : 0xfedcba9887658385ULL;
                    std::array<uint8_t,16> seed;
                    seed.fill(0xa5);
                    for (unsigned i = 0; i < width; ++i) seed[i+1] = value >> (8 * i);
                    for (auto* cpu : {ref.get(), trial.get()}) {
                        cpu->write(start, seed);
                        if (readonly) cpu->protect_data(data, extent, 4);
                    }
                    // Vary incoming CF/OF and seed ZF for a masked zero.
                    const uint64_t lhs = count == 64 ? 1 : (count & 0x22) ? 0 : 1ULL << 63;
                    const Registers input{.rip=pc, .rsp=stack, .rax=value, .rdi=address, .r11=value,
                        .rsi=4, .rcx=(value & ~255ULL) | count, .r8=lhs, .r9=1};
                    auto a = ref->create(input), b = trial->create(input);
                    auto compare = [&](unsigned n) {
                        auto deadline = std::chrono::steady_clock::now() + 3s;
                        auto x = ref->run(a, n, deadline), y = trial->run(b, n, deadline);
                        if (state(x) != state(y)) {
                            std::fprintf(stderr, "rotate pc=%llx frame=%u group=%u width=%u form=%u count=%u flags=%llx/%llx\n",
                                         pc, seq, group, width, form, count, x.state.rdx, y.state.rdx);
                            throw std::runtime_error("rotate exit or flags mismatch");
                        }
                        return x;
                    };
                    auto verify = [&](bool untouched) {
                        decltype(seed) left{}, right{};
                        ref->read(start, left);
                        trial->read(start, right);
                        check(left == right, "rotate memory or adjacent bytes");
                        if (untouched) check(left == seed, "unexpected rotate store");
                    };
                    if (budget <= 2) {
                        auto cut = compare(budget);
                        check(cut.reason == Reason::budget && cut.state.rip == (budget == 1 ? pc + 3 : trap),
                              "rotate budget cut");
                        verify(budget == 1 || !mem);
                    } else trial->profile_frame(seq++);
                    auto result = compare(64);
                    if (budget > 2) trial->profile_frame(seq++);
                    if (readonly || missing) {
                        check(result.reason == Reason::fault && result.state.rip == pc + 3 &&
                              result.fault_address == address &&
                              result.detail == (readonly ? "write_protected" : "read_unmapped"), "rotate fault");
                        if (readonly)
                            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
                    } else {
                        check(result.reason == Reason::service && result.trap_pc == trap, "rotate service");
                        check(compare(64).trap_pc == trap + 3, "rotate flags observer");
                    }
                    verify(readonly || missing || !mem || !(count & (bits - 1)));
                };
                auto trap = install(0xd2, 0);
                for (unsigned c : {0u,1u,2u,bits-1,bits,bits+1,31u,32u,63u,64u,255u}) probe(trap, c);
                for (unsigned n : {1,2}) probe(trap, 3, n);
                if (mem) {
                    probe(trap, 0, 64, true);
                    probe(trap, 3, 64, true);
                    probe(trap, 1, 64, false, true);
                    if (width > 1) probe(trap, 3, 64, false, false, true);
                }
                pc += 16;
                probe(install(0xd0, 1), 1);
                pc += 16;
                // Full turns of narrow operands still update CF and OF. A
                // masked zero preserves both but still needs a writable page.
                for (unsigned c : {0u,2u,bits,bits+1,32u,64u,255u}) {
                    const auto fixed = install(0xc0, c);
                    probe(fixed, c);
                    if (mem && c == 0) probe(fixed, c, 64, true);
                    pc += 16;
                }
            }
        }
    }
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
