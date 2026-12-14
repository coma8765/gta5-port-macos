#pragma once
#include "runtime/agc_interpolant.hpp"

#include <string_view>

inline void test_agc_interpolant() {
    using namespace ps5;
    constexpr uint64_t stack = 0x30000, shader = 0x50000, end = stack + 4096;
    auto engine = cpu::unicorn();
    engine->map(stack, 4096, 6);
    engine->map(end, 4096, 4);
    engine->map(shader, 4096, 4);
    engine->write(shader + 0x5a, std::array<uint8_t, 1>{2});
    auto frame = [](uint64_t sp) {
        return cpu::Registers{.rsp = sp, .rdi = sp + 8, .rsi = shader, .rbp = sp + 0x148};
    };
    const auto args = frame(stack + 8);
    std::array<uint8_t, 8192> original{};
    original.fill(0xa5);
    engine->write(stack, original);
    auto verify = [&](const auto& expected) {
        decltype(original) actual{};
        if (engine->memory().read(stack, actual) != cpu::CopyResult::ok || actual != expected)
            throw std::runtime_error("unexpected interpolant stack contents");
    };
    auto reject = [&](const cpu::Registers& r, std::string_view reason) {
        try {
            runtime::agc_interpolant(*engine, r);
        } catch (const std::runtime_error& error) {
            if (reason != error.what()) throw;
            verify(original);
            return;
        }
        throw std::runtime_error("accepted invalid interpolant call");
    };
    auto bad = args;
    bad.rdx = shader;
    reject(bad, "unsupported_interpolant_pixel_shader");
    bad = args;
    bad.rdi += 8;
    reject(bad, "invalid_interpolant_frame");
    bad = args;
    bad.rsi = shader + 1;
    reject(bad, "invalid_interpolant_primitive_shader");
    bad.rsi = UINT64_MAX;
    reject(bad, "invalid_interpolant_primitive_shader");
    reject(frame(end - 136), "invalid_interpolant_output");

    if (runtime::agc_interpolant(*engine, args))
        throw std::runtime_error("interpolant creation failed");
    auto expected = std::bit_cast<std::array<uint32_t, 2048>>(original);
    for (uint32_t i = 0; i < 32; ++i) {
        expected[4 + 2 * i] = 0x191 + i;
        expected[5 + 2 * i] = i;
    }
    verify(std::bit_cast<decltype(original)>(expected));
}
