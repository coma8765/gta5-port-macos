#pragma once
#include "runtime/agc_pixel_frame.hpp"

inline void test_agc_pixel_frame() {
    using namespace ps5;
    constexpr uint64_t stack = 0x100000, sp = stack + 0x108, bias = 0x800000;
    auto engine = cpu::unicorn();
    engine->map(stack, 16384, 6);
    auto store = [&](uint64_t offset, uint64_t word) {
        engine->write(sp + offset, std::bit_cast<std::array<uint8_t, 8>>(word));
    };
    auto valid = [&](uint64_t outer = 0) { return runtime::valid_pixel_frame(*engine, sp, bias, outer); };
    constexpr uint64_t inner[] = {0x25ae3, 0x256e3, 0x255e3};
    constexpr uint64_t outer[] = {0x1d434, 0x1d46d, 0x1d4a3};
    store(0x68, sp + 0xa8);
    store(0xa8, sp + 0xf8);
    store(0xf8, sp + 0x128);
    store(0x100, bias + 0x261637);
    for (size_t i = 0; i < 3; ++i) {
        store(0x70, bias + inner[i]);
        for (size_t j = 0; j < 3; ++j) {
            store(0xb0, bias + outer[j]);
            if (runtime::valid_pixel_writer(*engine, sp, bias, 16) != (i == 0 && j == 0) ||
                runtime::valid_pixel_writer(*engine, sp, bias, 28) != (i == 1 && j == 1) ||
                runtime::valid_pixel_writer(*engine, sp, bias, 20))
                throw std::runtime_error("wrong writer for selected pixel packet");
            if (valid() != (i == j) || valid(bias + outer[i]) != (i == j) ||
                valid(bias + outer[(i + 1) % 3]))
                throw std::runtime_error("pixel resource caller mismatch");
        }
    }
    for (auto offset : {0x68, 0xa8, 0xf8, 0x100}) {
        std::array<uint8_t, 8> saved{};
        engine->read(sp + offset, saved);
        store(offset, 0);
        if (valid()) throw std::runtime_error("changed pixel resource frame accepted");
        engine->write(sp + offset, saved);
    }
    if (runtime::valid_pixel_frame(*engine, stack + 16384 - 0x100, bias) ||
        runtime::valid_pixel_frame(*engine, UINT64_MAX - 7, bias) ||
        runtime::valid_pixel_frame(*engine, sp, UINT64_MAX))
        throw std::runtime_error("invalid pixel resource frame range accepted");
}
