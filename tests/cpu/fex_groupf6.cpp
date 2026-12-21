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
    struct Form { std::string_view name; uint8_t rex, rm; };
    // The same r/m bits select DH without REX and SIL with REX.
    constexpr Form forms[]{{"m8",0x41,0}, {"dh",0,0xc6}, {"sil",0x40,0xc6},
                           {"r9b",0x49,0xc1}, {"al",0,0xc0}, {"ah",0,0xc4}};
    for (unsigned group : {0, 2, 3, 4, 5, 6, 7}) {
        for (auto [name, rex, rm] : forms) {
            const bool mem = name == "m8";
            if (!mem && group < 4) continue;
            std::vector<uint8_t> bytes{0x83,0xf9,1}; // CMP ecx,1 seeds AF/CF or OF
            if (rex) bytes.push_back(rex);
            bytes.push_back(0xf6);
            bytes.push_back((group << 3) | rm);
            if (group == 0) bytes.push_back(0x81);
            const auto trap = pc + bytes.size();
            bytes.insert(bytes.end(), {0xcc,0x9c,0x41,0x5b,0xcc}); // observe PUSHFQ after profiling
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);

            auto probe = [&](uint16_t ax, uint8_t src, bool missing = false, bool readonly = false) {
                const auto addr = missing ? end : end - 1;
                const bool sign = group & 1;
                const uint8_t raw = name == "ah" ? ax >> 8 : name == "al" ? uint8_t(ax) : src;
                const int factor = sign ? int(int8_t(raw)) : int(raw);
                const int dividend = sign ? int(int16_t(ax)) : int(ax);
                // int32 can represent every quotient, including -32768 / -1.
                const int q = factor ? dividend / factor : 0;
                const int r = factor ? dividend % factor : 0;
                const bool divide = !missing && group >= 6 &&
                    (!factor || (sign ? q < -128 || q > 127 : q > 255));
                const char* kind = missing ? "missing" : readonly ? "protected" : divide ? "divide" : "native";
                const Registers regs{.rip=pc, .rsp=stack, .rax=0x9876543210ab0000ULL | ax,
                                     .rsi=0x8172635445362700ULL | (name == "sil" ? src : 0x71u),
                                     .rdx=0x123456789abc00efULL | ((name == "dh" ? uint64_t(src) : 0x73ULL) << 8),
                                     .rcx=(frame & 2) ? 0x80000000ULL : 0, .r8=addr,
                                     .r9=0xabba123456789000ULL | src};
                std::array<uint8_t, 3> before{0x19, 0xab, src};
                for (auto* cpu : {ref.get(), trial.get()}) {
                    cpu->write(end - before.size(), before);
                    if (readonly) cpu->protect_data(data, extent, 4);
                }
                auto a = ref->create(regs), b = trial->create(regs);
                auto compare = [&] {
                    const auto deadline = std::chrono::steady_clock::now() + 3s;
                    auto x = ref->run(a, 128, deadline), y = trial->run(b, 128, deadline);
                    if (state(x) != state(y)) throw std::runtime_error("F6 state or exit");
                    return x;
                };
                std::fprintf(stderr, "F6_CASE %u %u %s %s\n", frame, group, name.data(), kind);
                trial->profile_frame(frame++);
                auto x = compare();
                trial->profile_frame(frame++);
                if (missing || readonly || divide) {
                    if (x.reason != Reason::fault || x.state.rip != pc + 3 || x.state.rax != regs.rax ||
                        (divide && x.detail != "unsupported_interrupt"))
                        throw std::runtime_error("F6 precise exception");
                } else {
                    if (x.reason != Reason::service || x.trap_pc != trap || x.state.rdx != regs.rdx)
                        throw std::runtime_error("F6 service");
                    auto flags = compare();
                    if (flags.reason != Reason::service || flags.trap_pc != trap + 4)
                        throw std::runtime_error("F6 flags");
                    auto expected = regs.rax & ~0xffffULL;
                    if (group >= 6) {
                        expected |= uint8_t(q) | (uint16_t(uint8_t(r)) << 8);
                    } else if (group >= 4) {
                        const int product = (sign ? int(int8_t(ax)) : int(uint8_t(ax))) * factor;
                        expected |= uint16_t(product);
                        const uint8_t lo = uint8_t(product);
                        const bool overflow = sign ? product < -128 || product > 127 : product > 255;
                        const unsigned status = (overflow ? 0x801 : 0) | (lo & 0x80) | (!lo ? 0x40 : 0) |
                                                (std::popcount(lo) % 2 == 0 ? 4 : 0);
                        if ((flags.state.r11 & 0x8d5) != status) throw std::runtime_error("F6 product flags");
                    } else {
                        expected |= ax;
                    }
                    if (x.state.rax != expected) throw std::runtime_error("F6 partial AX write");
                }
                if (!missing && !readonly && (group == 2 || group == 3))
                    before.back() = uint8_t(group == 2 ? ~src : -src);
                for (auto* cpu : {ref.get(), trial.get()}) {
                    decltype(before) actual{};
                    cpu->read(end - before.size(), actual);
                    if (actual != before) throw std::runtime_error("F6 memory extent");
                    if (readonly) cpu->protect_data(data, extent, 6);
                }
            };
            if (group < 6) {
                probe(0x0000, 0);
                probe(0x0280, 2);
                probe(0xff80, 0xff);
                probe(0x037f, 3);
                probe(0x80ff, 0x80);
            } else {
                probe(17, 3);
                probe(0xffef, 0xfd);
                probe(0x0080, 0xff);
                probe(0x0100, 1);
                probe(0x8000, 0xff);
                probe(0, 0);
                probe(255, 1);
                probe(0xff80, 1);
                probe(0xff7f, 1);
                probe(127, 1);
            }
            if (mem) {
                probe(13, 3, true);
                if (group == 2 || group == 3) probe(13, 3, false, true);
            }
            pc += 32;
        }
    }
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
