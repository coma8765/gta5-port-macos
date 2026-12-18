#include "runtime/agc_acquire.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
constexpr uint64_t dcb = 0x100000;
constexpr uint64_t base = 0x200000;
constexpr uint64_t stack = 0x300000;
constexpr uint64_t size = 0x4000;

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
    require(engine.memory().read(address, bytes) == cpu::CopyResult::ok, "read failed");
    return std::bit_cast<T>(bytes);
}

void reject(auto&& action, const char* message) {
    try {
        action();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(message);
}
}

int main() {
    auto backend = cpu::unicorn();
    auto& engine = *backend;
    engine.map(dcb, size, 6);
    engine.map(base, size, 6);
    engine.map(stack, size, 6);
    engine.protect_data(base, size, 6);

    using Descriptor = std::array<uint64_t, 7>;
    constexpr uint64_t cursor = base + 0x100;
    put(engine, dcb, Descriptor{base, base + size, cursor, base + size, 0, 0, 0});
    put(engine, stack + 8, uint32_t{0x12345});
    const cpu::Registers args{.rsp = stack, .rdi = dcb, .rsi = 3, .rdx = 0x40,
                              .rcx = 0x16345, .r8 = 0x12345, .r9 = 0x345};
    const auto packet = agc_acquire_standalone(engine, args);
    require(packet == cursor && get<uint64_t>(engine, dcb + 16) == cursor + 32,
            "standalone acquire cursor");
    require(get<std::array<uint32_t, 8>>(engine, packet) ==
                std::array<uint32_t, 8>{0xc0065800, 0x80000040, 4, 0, 0x123, 0, 0x1234, 0x1e345},
            "standalone acquire packet");

    const auto before = get<Descriptor>(engine, dcb);
    put(engine, cursor + 32, uint32_t{0xdeadbeef});
    reject([&] { agc_acquire(engine, args, 0); }, "strict acquire accepted arbitrary poll");
    require(get<Descriptor>(engine, dcb) == before, "strict poll mutated DCB");
    reject([&] { agc_acquire_standalone(engine, cpu::Registers{.rsp = UINT64_MAX - 4, .rdi = dcb,
                                                                  .rsi = 1, .rdx = 0x40,
                                                                  .rcx = 0x123, .r8 = 0x100, .r9 = 32}); },
           "invalid standalone poll accepted");
    require(get<Descriptor>(engine, dcb) == before && get<uint32_t>(engine, cursor + 32) == 0xdeadbeef,
            "invalid standalone poll mutated state");
}
