#include "scoped_jump.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
}

int main() try {
    static_assert(scoped_setjmp_nid == "gNQ1V2vfXDE");
    constexpr uint64_t page = 0x4000, code = 0x100000, data = 0x9000000000;
    constexpr uint64_t buf = data + 128, stack = data + page - 256;
    constexpr uint64_t bp = 0xabcdeffedcba1234;
    constexpr std::array<uint64_t, 6> input{
        0x1234567887654321, 0x2222000000000012, 0x3333000000000013,
        0x4444000000000014, 0x5555000000000015, 0x00003f800000077f};
    // Load distinct callee-saved values and nondefault FP rounding modes.
    // CALL pushes the real continuation, then the service INT3 precedes RET.
    constexpr uint8_t program[]{
        0x48,0x8b,0x1e,      // mov rbx,[rsi]
        0x4c,0x8b,0x66,8,    // mov r12,[rsi+8]
        0x4c,0x8b,0x6e,16,   // mov r13,[rsi+16]
        0x4c,0x8b,0x76,24,   // mov r14,[rsi+24]
        0x4c,0x8b,0x7e,32,   // mov r15,[rsi+32]
        0xd9,0x6e,40,        // fldcw [rsi+40]
        0x0f,0xae,0x56,44,   // ldmxcsr [rsi+44]
        0xe8,1,0,0,0, 0xcc, 0xcc,0xc3};
    constexpr auto caller = code + sizeof(program) - 3;
    auto engine = cpu::unicorn();
    engine->map(code, page, 5);
    engine->map(data, page, 6);
    engine->write(code, program);
    engine->write(data, std::bit_cast<std::array<uint8_t, sizeof(input)>>(input));
    std::array<uint8_t, 96> sentinel{};
    sentinel.fill(0xa5);
    engine->write(buf, sentinel);
    const auto thread = engine->create({.rip=code, .rsp=stack, .rax=91, .rdi=buf, .rsi=data, .rbp=bp});
    auto run = [&] {
        return engine->run(thread, 64, std::chrono::steady_clock::now() + std::chrono::seconds(2));
    };
    auto snapshot = [&] {
        std::array<uint8_t, page> bytes{};
        engine->read(data, bytes);
        return bytes;
    };
    const auto entry = run();
    check(entry.reason == cpu::Reason::service && entry.trap_pc == caller + 1 &&
          entry.state.rsp == stack - 8 && entry.state.rdi == buf && entry.state.rbp == bp, "entry");
    auto reject = [&](uint64_t dest, uint64_t address, std::string_view reason) {
        auto args = entry.state;
        args.rdi = dest;
        const auto before = snapshot();
        try { scoped_setjmp(*engine, thread, args, address); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && snapshot() == before, "setjmp rejection changed memory");
            return;
        }
        throw std::runtime_error("setjmp accepted invalid frame");
    };
    reject(buf, caller + 1, "invalid_scoped_setjmp_return");
    for (auto dest : {uint64_t{0}, stack - 8, stack - 96, data + page - 88, UINT64_MAX - 8})
        reject(dest, caller, "invalid_scoped_jump_buffer");
    reject(code, caller, "unwritable_scoped_jump_buffer");

    // Switch contexts to require the paused thread's saved values.
    engine->create({.rip=code, .rsp=stack - 128});
    auto expected = snapshot();
    auto put = [&](size_t offset, auto value) {
        const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
        std::copy(bytes.begin(), bytes.end(), expected.begin() + (buf - data + offset));
    };
    put(0, caller);
    put(8, input[0]);
    put(16, stack);
    put(24, bp);
    for (size_t i = 1; i < 5; ++i) put(24 + i * 8, input[i]);
    put(64, uint16_t{0x077f});
    put(68, uint32_t{0x3f80});
    put(88, uint32_t{0});
    const auto value = scoped_setjmp(*engine, thread, entry.state, caller);
    check(value == 0 && snapshot() == expected, "saved guest state or preserved fields");
    engine->set_rax(thread, value);
    const auto resumed = run();
    check(resumed.reason == cpu::Reason::service && resumed.trap_pc == caller &&
          resumed.state.rsp == stack && resumed.state.rax == 0, "setjmp continuation");
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
}
