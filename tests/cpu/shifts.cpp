#include "ps5/cpu.hpp"

#include <array>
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

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Intel SDM vol. 2, SARX/SHLX/SHRX. VEX.L=0, shift counts wrap to
// five or six bits and the arithmetic status flags are unchanged.
void shifts(std::initializer_list<uint8_t> operation, bool left, bool wide, bool from_memory) {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(data, page, 6);
    std::vector<uint8_t> bytes{
        0x49, 0x89, 0xd4,                         // mov %rdx, %r12
        0x49, 0x89, 0xd7,                         // mov %rdx, %r15
        0x49, 0xc7, 0xc5, 0xff, 0xff, 0xff, 0xff, // mov $-1, %r13
        0x48, 0x89, 0xfd,                         // mov %rdi, %rbp
        0x48, 0x39, 0xce,                         // cmp %rcx, %rsi
        0x9c, 0x41, 0x5b,                         // pushfq; pop %r11
    };
    bytes.insert(bytes.end(), operation);
    bytes.insert(bytes.end(), {0x9c, 0x59, 0xcc}); // pushfq; pop %rcx; int3
    cpu->write(code, bytes);
    constexpr uint64_t input = 0x8070605087654321;
    // End exactly at the mapping boundary so a wider-than-requested load fails.
    const auto operand = data + page - (wide ? 8 : 4);
    const auto raw = std::bit_cast<std::array<uint8_t, 8>>(input);
    cpu->write(operand, std::span(raw).first(wide ? 8 : 4));

    for (auto count : std::array<uint64_t, 9>{0, 1, 31, 32, 33, 63, 64, 65, UINT64_MAX}) {
        const uint64_t comparison = count % 3 == 0 ? 0 : count % 3 == 1 ? 1 : uint64_t{1} << 63;
        const auto id = cpu->create({.rip = code, .rsp = data + 128,
                                     .rax = from_memory ? UINT64_MAX : input,
                                     .rdi = from_memory ? operand + 112 : input,
                                     .rsi = comparison, .rdx = count, .rcx = 1});
        const auto exit = cpu->run(id, 16, std::chrono::steady_clock::now() + 1s);
        check(exit.reason == Reason::service && exit.trap_pc == code + bytes.size() - 1,
              "BMI2 instruction did not reach service");
        check(exit.state.rsp == data + 128 && exit.state.r11 == exit.state.rcx,
              "BMI2 modified flags or stack");
        const auto shift = count % (wide ? 64 : 32);
        const uint64_t source = wide ? input : uint32_t(input);
        const auto shifted = left ? source << shift : source >> shift;
        check(exit.state.rax == (wide ? shifted : uint32_t(shifted)), "BMI2 shift or upper bits");
        check(exit.state.rdx == count, "BMI2 changed count register");
    }
}

void reserved_length() {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->write(code, std::array<uint8_t, 6>{0xc4, 0xe2, 0xed, 0xf7, 0xc7, 0xcc});
    auto id = cpu->create({.rip = code, .rax = 7, .rdi = 1, .rdx = 4});
    const auto exit = cpu->run(id, 2, std::chrono::steady_clock::now() + 1s);
    check(exit.reason == Reason::fault && exit.detail == "invalid_instruction" &&
          exit.state.rip == code && exit.state.rax == 7, "accepted BMI2 VEX.L=1");
}
}

int main() try {
    // shlxl %r12d, %eax, %r13d; mov %r13, %rax
    shifts({0xc4, 0x62, 0x19, 0xf7, 0xe8, 0x4c, 0x89, 0xe8}, true, false, false);
    shifts({0xc4, 0xe2, 0x03, 0xf7, 0x45, 0x90}, false, false, true); // shrxl %r15d, -112(%rbp), %eax
    shifts({0xc4, 0xe2, 0xe9, 0xf7, 0xc7}, true, true, false);       // shlxq %rdx, %rdi, %rax
    shifts({0xc4, 0xe2, 0xeb, 0xf7, 0x45, 0x90}, false, true, true);  // shrxq %rdx, -112(%rbp), %rax
    shifts({0xc4, 0xe2, 0x6b, 0xf7, 0xc0}, false, false, false);     // shrxl %edx, %eax, %eax
    shifts({0xc4, 0xe2, 0xe9, 0xf7, 0x45, 0x90}, true, true, true);   // shlxq %rdx, -112(%rbp), %rax
    reserved_length();
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
