#pragma once
#include "services/static_guard.hpp"

inline void test_static_guard() {
    using namespace ps5;
    constexpr uint64_t slot = 0x40000;
    auto engine = cpu::unicorn();
    engine->map(slot, 16384, 6);
    auto& memory = engine->memory();
    services::StaticGuard guard;
    using Word = std::array<uint8_t, 8>;
    auto value = [&] {
        Word result{};
        if (memory.read(slot, result) != cpu::CopyResult::ok) throw std::runtime_error("guard read");
        return result;
    };
    auto reject = [&](auto call) {
        const auto before = value();
        try { call(); } catch (const std::runtime_error&) {
            if (value() != before) throw std::runtime_error("failed guard changed memory");
            return;
        }
        throw std::runtime_error("invalid static guard accepted");
    };
    auto acquire = [&] { return guard.acquire(memory, slot); };
    auto release = [&] { return guard.release(memory, slot); };
    reject(release);
    for (auto addr : {uint64_t{0}, slot + 1, slot + 16384, UINT64_MAX - 7})
        reject([&] { guard.acquire(memory, addr); });
    for (auto word : {Word{0, 1}, Word{1, 1}, Word{2}, Word{0, 0, 1}}) {
        engine->write(slot, word);
        reject(acquire);
    }
    engine->write(slot, Word{});
    engine->protect_data(slot, 16384, 4);
    reject(acquire);
    engine->protect_data(slot, 16384, 6);
    if (acquire() != 1 || value() != Word{0, 1}) throw std::runtime_error("guard acquisition");
    reject(acquire);
    reject([&] { guard.release(memory, slot + 8); });
    reject([&] { services::StaticGuard{}.release(memory, slot); });
    engine->write(slot, Word{});
    reject(release);
    engine->write(slot, Word{0, 1});
    engine->protect_data(slot, 16384, 4);
    reject(release);
    engine->protect_data(slot, 16384, 6);
    if (release() || value() != Word{1} || acquire() || value() != Word{1})
        throw std::runtime_error("guard completion");
    reject(release);
    reject([&] { guard.acquire(memory, slot + 8); });
    engine->write(slot, Word{});
    reject(acquire);
    if (services::StaticGuard{}.acquire(memory, slot) != 1)
        throw std::runtime_error("guard state leaked across sessions");

    services::ContinuingStaticGuards continuing;
    const auto first = slot + 16, second = slot + 24;
    auto invoke = [&](uint64_t address, bool enter) {
        return continuing.call(memory, address, enter, first, second + 8);
    };
    reject([&] { invoke(slot, true); });
    reject([&] { invoke(second + 8, true); });
    reject([&] { invoke(first, false); });
    if (invoke(first, true) != 1 || invoke(second, true) != 1)
        throw std::runtime_error("distinct nested guards refused");
    reject([&] { invoke(first, true); });
    if (invoke(second, false) || invoke(first, false) || invoke(second, true) || invoke(first, true))
        throw std::runtime_error("continuing guard completion");
    reject([&] { invoke(first, false); });
}
