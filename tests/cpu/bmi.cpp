#include "ps5/cpu.hpp"

#include <bit>
#include <chrono>
#include <initializer_list>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, page = 4096;

// Intel SDM vol. 2 BEXTR. The low two control bytes are start and
// length. Only ZF, CF and OF have specified arithmetic flag results.
void extract(std::initializer_list<uint8_t> op, bool memory = false) {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(data, page, 6);
    std::vector<uint8_t> bytes{0xb1, 0x80, 0x80, 0xc1, 0x80}; // mov $128,%cl; add $128,%cl
    bytes.insert(bytes.end(), op);
    bytes.insert(bytes.end(), {0x9c, 0x59, 0xcc}); // pushfq; pop %rcx; int3
    cpu->write(code, bytes);
    constexpr uint64_t source = 0xfedcba9887654321;
    constexpr auto operand = data + page - 4;
    cpu->write(operand, std::bit_cast<std::array<uint8_t, 4>>(uint32_t(source)));
    struct Example { uint16_t control; uint32_t expected; };
    constexpr Example examples[]{
        {0x0804, 0x32}, {0x0000, 0}, {0x2000, 0x87654321}, {0xff00, 0x87654321},
        {0x011f, 1}, {0xff1c, 8}, {0x0120, 0}, {0xffff, 0}, {0x0101, 0}
    };
    for (const auto [control, expected] : examples) {
        const auto selector = 0x12345678abcd0000ull | control;
        const auto id = cpu->create({.rip = code, .rsp = data + 128, .rax = UINT64_MAX,
                                     .rdi = memory ? operand + 112 : source, .rdx = selector,
                                     .r8 = source, .r9 = selector});
        const auto exit = cpu->run(id, 12, std::chrono::steady_clock::now() + 1s);
        if (exit.reason != Reason::service || exit.trap_pc != code + bytes.size() - 1 ||
            exit.state.rax != expected || (exit.state.rcx & 0x841) != (expected ? 0 : 0x40) ||
            exit.state.rsp != data + 128 || exit.state.rdx != selector) {
            throw std::runtime_error("incorrect BEXTR result");
        }
    }
}

void full_width() {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(data, page, 6);
    constexpr uint64_t operand = data + page - 8, sign = 1ULL << 63;
    cpu->write(operand, std::bit_cast<std::array<uint8_t, 8>>(sign));
    // Keep the expected results independent of both instruction lowerers.
    constexpr uint8_t bytes[]{
        0xc4,0xe2,0xe8,0xf7,0x07,0x9c,0x59,0xcc, // BEXTR RAX,[RDI],RDX
        0xc4,0xe2,0xe8,0xf5,0x07,0x9c,0x59,0xcc, // BZHI RAX,[RDI],RDX
        0xc4,0xe2,0xf8,0xf3,0xda,0x9c,0x59,0xcc, // BLSI RAX,RDX
    };
    cpu->write(code, bytes);
    struct Case { unsigned offset; uint64_t input, result, mask, flags; };
    constexpr Case cases[]{
        {0,0x4000,sign,0x841,0}, {0,0x013f,1,0x841,0},
        {8,63,0,0x8c1,0x40}, {8,64,sign,0x8c1,0x81},
        {16,0,0,0x8c1,0x40}, {16,sign,sign,0x8c1,0x81},
    };
    for (auto c : cases) {
        const auto id = cpu->create({.rip = code+c.offset, .rsp = data+128, .rdi = operand, .rdx = c.input});
        const auto exit = cpu->run(id, 4, std::chrono::steady_clock::now() + 1s);
        if (exit.reason != Reason::service || exit.state.rax != c.result ||
            (exit.state.rcx & c.mask) != c.flags || exit.state.rsp != data+128)
            throw std::runtime_error("full-width BMI result or flags");
    }
}

void fault(std::initializer_list<uint8_t> op, std::string_view detail,
           std::optional<uint64_t> address = {}) {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(data, page, 2); // write-only
    cpu->write(code, std::span(op.begin(), op.size()));
    auto id = cpu->create({.rip = code, .rax = UINT64_MAX, .rdi = data, .rdx = 0x2000});
    const auto exit = cpu->run(id, 1, std::chrono::steady_clock::now() + 1s);
    if (exit.reason != Reason::fault || exit.detail != detail || exit.fault_address != address ||
        exit.state.rip != code || exit.state.rax != UINT64_MAX)
        throw std::runtime_error("BEXTR fault did not preserve instruction state");
}
}

int main() try {
    full_width();
    extract({0xc4, 0xe2, 0x68, 0xf7, 0xc7}); // bextr %edx,%edi,%eax
    extract({0xc4, 0xe2, 0x68, 0xf7, 0x47, 0x90}, true); // bextr %edx,-112(%rdi),%eax
    extract({0xc4, 0x42, 0x30, 0xf7, 0xd8, 0x4c, 0x89, 0xd8}); // bextr %r9d,%r8d,%r11d; mov %r11,%rax
    extract({0xc4, 0xe2, 0x68, 0xf7, 0xff, 0x48, 0x89, 0xf8}); // destination aliases source
    fault({0xc4, 0xe2, 0x6c, 0xf7, 0xc7}, "invalid_instruction"); // VEX.L=1
    fault({0xc4, 0xe2, 0x68, 0xf7, 0x47, 0x04}, "read_protected", data + 4);
    fault({0xc4, 0xe2, 0xe8, 0xf7, 0x47, 0x04}, "read_protected", data + 4);
    fault({0xc4, 0xe2, 0x68, 0xf7, 0x47, 0xfc}, "read_unmapped", data - 4);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
