#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <initializer_list>
#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x100000, page = 4096, data = code + page, source = 0x200000;
using Ymm = std::array<uint8_t, 32>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

Ymm pattern(uint8_t seed) {
    Ymm bytes{};
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = seed + 3 * i;
    return bytes;
}

Ymm read(Engine& cpu, uint64_t address) {
    Ymm bytes{};
    cpu.read(address, bytes);
    return bytes;
}

auto program(std::initializer_list<uint8_t> bytes) {
    auto cpu = unicorn();
    cpu->map(code, page, 1); // Execute-only like the live entry module.
    cpu->write(code, {bytes.begin(), bytes.size()});
    cpu->map(data, page, 6);
    return cpu;
}

Exit run(Engine& cpu, unsigned thread, uint64_t budget = 32, uint64_t stop = 0) {
    return cpu.run(thread, budget, std::chrono::steady_clock::now() + 1s, stop);
}

void interleaved() {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x02,                         // vmovdqu (%rdx), %ymm0
        0xc5, 0xfe, 0x7f, 0x05, 0x01, 0x10, 0x00, 0x00, // vmovdqu %ymm0, 4097(%rip)
        0xcc,
    });
    constexpr auto dest = data + 13;
    const auto first = pattern(1), second = pattern(111), guard = pattern(155);
    cpu->write(dest, guard);
    cpu->write(data + 67, first);
    cpu->write(data + 107, second);
    auto a = cpu->create({.rip = code, .rdx = data + 67});
    auto b = cpu->create({.rip = code, .rdx = data + 107});
    auto stopped = run(*cpu, a, 10, code);
    check(stopped.reason == Reason::stopped && stopped.state.rip == code && !cpu->began_execution(),
          "stop before vector dispatch");
    auto exhausted = run(*cpu, a, 1);
    check(exhausted.reason == Reason::budget && exhausted.state.rip == code + 4 &&
          cpu->began_execution(), "vector instruction budget");
    stopped = run(*cpu, b, 10, code + 4);
    check(stopped.reason == Reason::stopped && stopped.state.rip == code + 4 &&
          read(*cpu, dest) == guard, "stop before RIP-relative store");
    // Both saved threads must use their original samples after resumption.
    cpu->write(data + 67, guard);
    cpu->write(data + 107, guard);
    exhausted = run(*cpu, a, 1);
    check(exhausted.reason == Reason::budget && exhausted.state.rip == code + 12 &&
          read(*cpu, dest) == first, "thread A vector restore");
    check(run(*cpu, b, 2).reason == Reason::service && read(*cpu, dest) == second,
          "thread B vector restore");
    check(run(*cpu, a, 1).trap_pc == code + 12, "resume at INT3");
}

void displacements() {
    auto cpu = program({
        0xc5, 0xfc, 0x10, 0x4a, 0xef,                   // vmovups -17(%rdx), %ymm1
        0xc5, 0xfc, 0x11, 0x8f, 0x01, 0x01, 0x00, 0x00, // vmovups %ymm1, 257(%rdi)
        0xc5, 0xfc, 0x10, 0x82, 0xff, 0xfe, 0xff, 0xff, // vmovups -257(%rdx), %ymm0
        0xc5, 0xfc, 0x11, 0x47, 0x13,                   // vmovups %ymm0, 19(%rdi)
        0xcc,
    });
    constexpr uint64_t from = data + 300, to = data + 600;
    cpu->write(from - 17, pattern(14));
    cpu->write(from - 257, pattern(120));
    auto thread = cpu->create({.rip = code, .rdi = to, .rdx = from});
    check(run(*cpu, thread, 5).reason == Reason::service, "VMOVUPS dispatch");
    check(read(*cpu, to + 257) == pattern(14), "VMOVUPS disp8 load or disp32 store");
    check(read(*cpu, to + 19) == pattern(120), "VMOVUPS disp32 load or disp8 store");
}

void lanes() {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x02,       // vmovdqu (%rdx), %ymm0
        0xc5, 0xf5, 0x76, 0xc9,       // vpcmpeqd %ymm1, %ymm1, %ymm1
        0xc5, 0xfc, 0x11, 0x4f, 0x00, // vmovups %ymm1, 0(%rdi)
        0xc5, 0xf8, 0x57, 0xc0,       // vxorps %xmm0, %xmm0, %xmm0
        0xc5, 0xfc, 0x11, 0x47, 0x20, // vmovups %ymm0, 32(%rdi)
        0xc5, 0xfe, 0x6f, 0x02,       // vmovdqu (%rdx), %ymm0
        0xc5, 0xf8, 0x77,             // vzeroupper
        0xc5, 0xfc, 0x11, 0x47, 0x40, // vmovups %ymm0, 64(%rdi)
        0xc5, 0xfc, 0x11, 0x4f, 0x60, // vmovups %ymm1, 96(%rdi)
        0xcc,
    });
    auto input = pattern(4);
    Ymm ones;
    ones.fill(0xff);
    cpu->write(data + 256, input);
    cpu->write(data + 32, ones);
    auto id = cpu->create({.rip = code, .rdi = data, .rdx = data + 256});
    check(run(*cpu, id, 10).reason == Reason::service, "vector arithmetic dispatch");
    check(read(*cpu, data) == ones, "self-compare lanes");
    check(read(*cpu, data + 32) == Ymm{}, "XMM XOR must clear the entire YMM destination");
    std::fill(input.begin() + 16, input.end(), 0);
    std::fill(ones.begin() + 16, ones.end(), 0);
    check(read(*cpu, data + 64) == input && read(*cpu, data + 96) == ones,
          "VZEROUPPER low-lane preservation");
}

void boundary(bool store, unsigned suffix) {
    auto cpu = program({
        0xc5, 0xfe, 0x6f, 0x02,       // vmovdqu (%rdx), %ymm0
        0xc5, 0xfc, 0x11, 0x47, 0x01, // vmovups %ymm0, 1(%rdi)
        0xcc,
    });
    constexpr auto edge = source + page, operand = edge - 19;
    cpu->map(source, page, 6);
    if (suffix) cpu->map(edge, page, suffix);
    const auto original = pattern(123), sample = pattern(31);
    cpu->write(data, sample);
    cpu->write(operand, std::span(original).first(19));
    if (suffix) cpu->write(edge, std::span(original).last(13));
    auto id = cpu->create({.rip = code, .rdi = (store ? operand : data) - 1,
                           .rdx = store ? data : operand});
    const auto result = run(*cpu, id);
    if (suffix == 6) {
        check(result.reason == Reason::service, "valid page crossing");
        check(read(*cpu, store ? operand : data) == (store ? sample : original), "split operand");
        return;
    }
    const auto expected = store ? (suffix ? "write_protected" : "write_unmapped")
                                : (suffix ? "read_protected" : "read_unmapped");
    check(result.reason == Reason::fault && result.detail == expected &&
          result.state.rip == code + (store ? 4 : 0), "wrong vector memory fault");
    check(result.fault_address == operand, "missing fault address");
    if (!suffix) cpu->map(edge, page, 6);
    auto unchanged = original;
    if (!suffix) std::fill(unchanged.begin() + 19, unchanged.end(), 0);
    check(read(*cpu, operand) == unchanged && read(*cpu, data) == sample, "partial vector access");
    if (!store)
        check(std::bit_cast<uint32_t>(cpu->scalar_args(id)[0]) == 0, "partial load changed XMM0");
}

void unsupported() {
    // VMOVDQU with a reserved VEX.vvvv field.
    auto cpu = program({0xc5, 0xf6, 0x6f, 0x02, 0xcc});
    auto id = cpu->create({.rip = code, .rdx = data});
    const auto result = run(*cpu, id);
    check(result.reason == Reason::fault && result.detail == "invalid_instruction" &&
          result.state.rip == code, "reserved VEX encoding accepted");
}
}

int main() try {
    interleaved();
    displacements();
    lanes();
    for (bool store : {true, false}) {
        boundary(store, 6);
        boundary(store, 0);
        boundary(store, store ? 4 : 2);
    }
    unsupported();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
