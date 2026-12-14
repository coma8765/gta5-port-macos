#pragma once
#include "embedded.hpp"

inline void test_embedded_sites() {
    using namespace ps5;
    using namespace runtime;
    constexpr uint64_t bias = 0x800000, main_sp = 0x700000;
    auto engine = cpu::unicorn();
    engine->map(bias + 0x39000, 4096, 1);
    engine->map(bias + 0x2254000, 0x8000, 6);
    engine->map(bias + 0x225c000, 0x8000, 4);
    engine->map(bias + 0x2d77000, 4096, 6);
    auto write = [&](uint32_t offset, auto value) {
        engine->write(bias + offset, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    // Synthetic programs with two different aligned strides. The fixture emits
    // instructions from a moving cursor rather than using the profile's PC formula.
    uint32_t pc = 0x39783, header = 0x2254000, program = 0x225c000;
    auto emit = [&](uint8_t byte) { write(pc++, byte); };
    auto relative = [&](uint32_t target, unsigned trailing = 0) {
        write(pc, target - pc - 4 - trailing);
        pc += 4;
    };
    auto lea = [&](uint8_t modrm, uint32_t target) {
        emit(0x48);
        emit(0x8d);
        emit(modrm);
        relative(target);
    };
    for (unsigned i = 0; i < 62; ++i) {
        const uint32_t size = i == 4 ? 328 : i < 46 ? 304 : i == 46 ? 352 : 344;
        const uint32_t length = i < 44 ? 272 : i == 61 ? 176 : 160;
        write(header + 64, size);
        write(header + 68, length);
        write(header + 90, uint8_t(i < 46 ? 0 : i == 46 ? 2 : 1));
        lea(0x35, header);
        lea(0x15, program);
        lea(0x3d, 0x2d77740 + i * 8);
        if (!i) {
            emit(0xc6);
            emit(0x05);
            relative(0x2d7773d, 1);
            emit(1);
        }
        emit(0xe8);
        relative(0x22bd0);
        pc += i < 57 ? 8 : 4;
        header += size;
        program += i < 44 ? 512 : 256;
    }
    auto sites = [&] { return live_profile::embedded_sites(*engine, bias, main_sp); };
    const auto calls = sites();
    if (calls.size() != 62 || calls[46].embedded_type != 2 || calls.front().embedded_code_bytes != 272 ||
        calls.back().return_pc != bias + 0x39fae || calls.back().length != bias + 0x2262900 ||
        !calls.front().callers || calls.front().callers->rbp != main_sp - 0x5d0)
        throw std::runtime_error("incorrect embedded shader sites");
    auto reject = [&](uint32_t offset, auto changed, auto original) {
        write(offset, changed);
        try {
            sites();
        } catch (const std::runtime_error&) {
            write(offset, original);
            return;
        }
        throw std::runtime_error("accepted changed embedded shader profile");
    };
    reject(0x2d7773d, uint8_t{1}, uint8_t{0});
    reject(0x39798, uint8_t{0}, uint8_t{0xc6});
    reject(0x2254000 + 68, 256u, 272u); // Next LEA skips a whole block.
    reject(0x2254000 + 90, uint8_t{1}, uint8_t{0});
    reject(0x2258ae8 + 68, 160u, 176u); // Last program leaves an unchecked tail.
    reject(0x39fa4, uint8_t{0x35}, uint8_t{0x3d});
    reject(0x39fa9, uint8_t{0xe9}, uint8_t{0xe8});
}
