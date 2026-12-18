#include "runtime/agc_dynamic.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t page = 16 * 1024;
constexpr uint64_t dcb = 0x100000;
constexpr uint64_t base = 0x200000;
constexpr uint64_t stack = 0x300000;
constexpr uint64_t cursor = base + 0x100;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class T>
void put(cpu::Engine& engine, uint64_t address, const T& value) {
    engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(T)>>(value));
}

template<class T>
T get(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    require(engine.memory().read(address, bytes) == cpu::CopyResult::ok, "readback failed");
    return std::bit_cast<T>(bytes);
}

void reject(auto&& action, const char* message) {
    try { action(); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error(message);
}

void expect_action(cpu::Engine& engine, uint64_t dcb, uint64_t stack, uint64_t cursor,
                   uint64_t action, uint32_t expected_word1) {
    put(engine, dcb, std::array<uint64_t, 7>{base, base + page, cursor, base + page, 0, 0, 0});
    put(engine, stack + 8, uint8_t{0});
    put(engine, stack + 16, uint64_t{0});
    put(engine, stack + 24, uint16_t{0});
    put(engine, stack + 32, uint16_t{0});
    put(engine, stack + 40, uint8_t{0});
    put(engine, stack + 48, uint32_t{0});
    const cpu::Registers args{.rsp = stack, .rdi = dcb, .rsi = action};
    DynamicScratchState state;
    require(state.scratch(engine, args, ScratchOp::release) == cursor, "raw action release failed");
    require(get<uint32_t>(engine, cursor + 4) == expected_word1, "raw action event mismatch");
}
}

int main() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(dcb, page, 6);
    engine.map(base, page, 6);
    engine.map(stack, page, 6);
    engine.protect_data(base, page, 6);
    put(engine, dcb, std::array<uint64_t, 7>{base, base + page, cursor, base + page, 0, 0, 0});
    put(engine, stack + 8, uint8_t{2});
    put(engine, stack + 16, uint64_t{0x1122334455667788ull});
    put(engine, stack + 24, uint16_t{0xabcd});
    put(engine, stack + 32, uint16_t{0x1234});
    put(engine, stack + 40, uint8_t{1});
    put(engine, stack + 48, uint32_t{UINT32_MAX});

    const cpu::Registers args{.rsp = stack, .rdi = dcb, .rsi = 0x32, .rdx = 0x1101,
                              .rcx = 5, .r8 = 7, .r9 = 0x12347};
    DynamicScratchState state;
    require(state.scratch(engine, args, ScratchOp::release) == cursor && !state.active(),
            "inactive release was not standalone");
    require(get<std::array<uint32_t, 8>>(engine, cursor) ==
                std::array<uint32_t, 8>{0xc0064900, 0x06301632, 0x41010000, 0x12340,
                                        0, 0x55667788, 0x11223344, 0x07ffffff},
            "release packet mismatch");

    expect_action(engine, dcb, stack, cursor, 0x40, 0x00000600);
    expect_action(engine, dcb, stack, cursor, 0xff, 0x0000063f);
    expect_action(engine, dcb, stack, cursor, 0x12f, 0x0000062f);

    const auto before = get<std::array<uint64_t, 7>>(engine, dcb);
    put(engine, cursor + 32, uint32_t{0xdeadbeef});
    reject([&] { agc_release_standalone(engine, cpu::Registers{.rsp = UINT64_MAX - 4, .rdi = dcb}); },
           "invalid release stack accepted");
    require(get<std::array<uint64_t, 7>>(engine, dcb) == before &&
                get<uint32_t>(engine, cursor + 32) == 0xdeadbeef,
            "release rejection changed state");
}
