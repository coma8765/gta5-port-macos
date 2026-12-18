#include "runtime/agc_interpolant.hpp"
#include "runtime/agc_pixel.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t base = 0x200000;
constexpr uint64_t primitive = base + 0x1000;
constexpr uint64_t geometry = base + 0x4000;
constexpr uint64_t pixel = base + 0x8000;
constexpr uint64_t output = base + 0xc000;
constexpr uint64_t stack = base + 0x10000;

template <class T>
void put(cpu::Engine& engine, uint64_t address, const T& value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}

template <class T>
T get(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    if (engine.memory().read(address, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("mapping readback failed");
    return std::bit_cast<T>(bytes);
}

void expect_throw(auto&& fn, const char* message) {
    try { fn(); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error(message);
}

void shader_header(cpu::Engine& engine, uint64_t address, uint8_t stage, uint32_t size,
                   uint64_t semantics, uint32_t count, bool pixel_stage) {
    put(engine, address + 64, size);
    put(engine, address + 90, stage);
    if (pixel_stage) {
        put(engine, address + 48, semantics);
        put(engine, address + 80, count);
    } else {
        put(engine, address + 56, semantics);
        put(engine, address + 86, uint16_t(count));
    }
}

std::array<uint32_t, 64> identity() {
    std::array<uint32_t, 64> words{};
    for (uint32_t i = 0; i < 32; ++i) {
        words[2 * i] = 0x191 + i;
        words[2 * i + 1] = i;
    }
    return words;
}

void test_null_ps_and_legacy() {
    auto engine = cpu::unicorn();
    engine->map(base, 0x30000, 6);
    put(*engine, primitive + 64, uint32_t{376});
    put(*engine, primitive + 0x5a, uint8_t{2});
    put(*engine, output, std::array<uint8_t, 256>{0x5a});
    if (agc_interpolant_mapping(*engine, output, primitive) != 0 ||
        get<std::array<uint32_t, 64>>(*engine, output) != identity())
        throw std::runtime_error("null-PS identity mapping mismatch");
    expect_throw([&] { agc_interpolant_mapping(*engine, output + 2, primitive); },
                 "unaligned pure interpolant output accepted");
    put(*engine, output, std::array<uint8_t, 256>{0x5a});
    expect_throw([&] { agc_interpolant_mapping(*engine, primitive + 128, primitive); },
                 "full primitive image overlap accepted");
    if (get<std::array<uint8_t, 256>>(*engine, output) != std::array<uint8_t, 256>{0x5a})
        throw std::runtime_error("full primitive overlap changed output");
    put(*engine, stack + 8, std::array<uint8_t, 256>{0x42});
    const cpu::Registers legacy{.rsp = stack + 8, .rdi = stack + 16, .rsi = primitive,
                                .rbp = stack + 0x150};
    if (agc_interpolant(*engine, legacy) != 0 ||
        get<std::array<uint32_t, 64>>(*engine, legacy.rdi) != identity())
        throw std::runtime_error("legacy interpolant wrapper changed behavior");
    auto wrong = legacy;
    wrong.rbp += 8;
    expect_throw([&] { agc_interpolant(*engine, wrong); },
                 "legacy interpolant wrapper accepted wrong frame");
}

void test_ps_gs_mapping_and_negatives() {
    auto engine = cpu::unicorn();
    engine->map(base, 0x30000, 6);
    shader_header(*engine, geometry, 2, 376, geometry + 364, 3, false);
    shader_header(*engine, pixel, 1, 368, pixel + 352, 4, true);
    put(*engine, geometry + 364, std::array<uint32_t, 3>{0x00000007, 0x00000907, 0x00002502});
    put(*engine, pixel + 352, std::array<uint32_t, 4>{0x20000007, 0x10400002,
                                                       0x01000007, 0x30400008});
    const auto sentinel = std::array<uint8_t, 256>{0xa5};
    put(*engine, output, sentinel);
    if (agc_pixel_mapping(*engine, output, geometry, pixel) != 0)
        throw std::runtime_error("PS/GS mapping failed");
    auto mapped = get<std::array<uint32_t, 64>>(*engine, output);
    if (mapped[1] != 0x200 || mapped[3] != 0x505 || mapped[5] != 0x420 || mapped[7] != 0x320)
        throw std::runtime_error("PS/GS semantic mapping mismatch");

    put(*engine, output, sentinel);
    expect_throw([&] { agc_pixel_mapping(*engine, output, 0, 0); },
                 "null PS/GS accepted by non-null mapping helper");

    auto reject_unchanged = [&](auto&& fn, const char* message) {
        put(*engine, output, sentinel);
        expect_throw(fn, message);
        if (get<std::array<uint8_t, 256>>(*engine, output) != sentinel)
            throw std::runtime_error("rejected mapping changed output");
    };
    reject_unchanged([&] { agc_pixel_mapping(*engine, output + 2, geometry, pixel); },
                     "unaligned pixel output accepted");
    reject_unchanged([&] { agc_pixel_mapping(*engine, pixel + 8, geometry, pixel); },
                     "pixel output/resource overlap accepted");
    put(*engine, pixel + 90, uint8_t{2});
    reject_unchanged([&] { agc_pixel_mapping(*engine, output, geometry, pixel); },
                     "wrong pixel shader stage accepted");
    put(*engine, pixel + 90, uint8_t{1});
    put(*engine, pixel + 80, uint32_t{33});
    reject_unchanged([&] { agc_pixel_mapping(*engine, output, geometry, pixel); },
                     "oversized PS semantics accepted");
    put(*engine, pixel + 80, uint32_t{4});
    put(*engine, pixel + 352, uint32_t{0x00200008});
    reject_unchanged([&] { agc_pixel_mapping(*engine, output, geometry, pixel); },
                     "unsupported PS f16 semantic accepted");
    put(*engine, pixel + 352, uint32_t{0x20000007});

    const cpu::Registers legacy{.rsp = stack + 8, .rdi = stack + 16,
                                .rsi = geometry, .rdx = pixel, .rbp = stack + 0x140};
    if (agc_pixel(*engine, legacy) != 0)
        throw std::runtime_error("legacy pixel wrapper changed behavior");
    auto wrong = legacy;
    wrong.rbp += 8;
    expect_throw([&] { agc_pixel(*engine, wrong); }, "legacy pixel wrapper accepted wrong frame");
}
}

int main() {
    test_null_ps_and_legacy();
    test_ps_gs_mapping_and_negatives();
    return 0;
}
