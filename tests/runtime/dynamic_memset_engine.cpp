#include "services/memory.hpp"
#include "services/scalar_math.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::services;

namespace {
constexpr uint64_t page = 16 * 1024;
constexpr uint64_t data = 0x40000;
constexpr uint64_t protected_page = data + page;
constexpr uint64_t unmapped_page = protected_page + page;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class T>
T read(cpu::Engine& engine, uint64_t address) {
    T value{};
    engine.read(address, value);
    return value;
}

void require_error(auto&& operation, const char* expected, const char* failure) {
    try {
        operation();
    } catch (const std::runtime_error& error) {
        require(error.what() == std::string_view(expected), failure);
        return;
    }
    throw std::runtime_error(failure);
}

void test_engine_memset() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(data, page, 6);
    engine.map(protected_page, page, 4);
    engine.map(unmapped_page, page, 6);
    engine.protect_data(data, page, 6);
    engine.protect_data(unmapped_page, page, 6);

    constexpr uint64_t destination = data + 0x321;
    constexpr uint64_t length = 848;
    std::array<uint8_t, page> initial{};
    initial.fill(0xa5);
    engine.write(data, initial);
    require(guest_memset(engine.memory(), destination, 0x1aa, length) == destination,
            "memset returned wrong destination");
    const auto filled = read<std::array<uint8_t, length>>(engine, destination);
    require(std::ranges::all_of(filled, [](uint8_t value) { return value == 0xaa; }),
            "memset did not use the low byte");
    require(read<std::array<uint8_t, 1>>(engine, destination - 1)[0] == 0xa5 &&
                read<std::array<uint8_t, 1>>(engine, destination + length)[0] == 0xa5,
            "memset changed guards");

    constexpr uint64_t protected_start = protected_page - 8;
    const auto protected_before = read<std::array<uint8_t, 16>>(engine, protected_start);
    require_error([&] { guest_memset(engine.memory(), protected_start, 0x5c, 16); },
                  "memset_write_denied", "protected cross-page memset accepted");
    require(read<std::array<uint8_t, 16>>(engine, protected_start) == protected_before,
            "protected cross-page memset partially changed memory");

    engine.write(unmapped_page, initial);
    constexpr uint64_t unmapped_start = unmapped_page + page - 8;
    const auto unmapped_before = read<std::array<uint8_t, 8>>(engine, unmapped_start);
    require_error([&] { guest_memset(engine.memory(), unmapped_start, 0x33, 16); },
                  "memset_write_denied", "unmapped cross-page memset accepted");
    require(read<std::array<uint8_t, 8>>(engine, unmapped_start) == unmapped_before,
            "unmapped cross-page memset partially changed memory");

    require(guest_memset(engine.memory(), destination, 0x44, 0) == destination,
            "zero-length memset returned wrong destination");
    require(read<std::array<uint8_t, 1>>(engine, destination)[0] == 0xaa,
            "zero-length memset changed memory");
    require_error([&] { guest_memset(engine.memory(), destination, 0, 1024 * 1024 + 1); },
                  "memset_limit", "oversized memset accepted");

    constexpr uint64_t exponent = destination + length + 16;
    require(guest_frexpf(engine.memory(), -0.25f, exponent) == -0.5f &&
                std::bit_cast<int32_t>(read<std::array<uint8_t, 4>>(engine, exponent)) == -1 &&
                read<std::array<uint8_t, 1>>(engine, exponent + 4)[0] == 0xa5,
            "frexpf exponent or fraction differs");
    const auto prior = read<std::array<uint8_t, 4>>(engine, protected_page - 2);
    require_error([&] { guest_frexpf(engine.memory(), 8, protected_page - 2); },
                  "frexpf_write_denied", "protected frexpf exponent write accepted");
    require(read<std::array<uint8_t, 4>>(engine, protected_page - 2) == prior,
            "frexpf partially published its exponent");

    guest_sincosf(engine.memory(), -0.f, exponent + 4, exponent);
    const auto pair = std::bit_cast<std::array<float, 2>>(read<std::array<uint8_t, 8>>(engine, exponent));
    require(pair[0] == 1 && pair[1] == 0 && std::signbit(pair[1]), "sincosf reordered the two outputs");
    const auto before_sincos = read<std::array<uint8_t, 8>>(engine, protected_page - 4);
    require_error([&] { guest_sincosf(engine.memory(), 1, protected_page - 4, protected_page); },
                  "sincosf_write_denied", "protected sincosf output pair accepted");
    require(read<std::array<uint8_t, 8>>(engine, protected_page - 4) == before_sincos,
            "sincosf partially published a pair");
}
}

int main() {
    test_engine_memset();
}
