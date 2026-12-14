#pragma once
#include "runtime/agc_viewport.hpp"
#include "services/memory.hpp"

template<size_t Count>
inline void test_viewport_pairs() {
    using namespace ps5;
    constexpr uint64_t layout = 0x100000, source = 0x110000, table = 0x120000;
    auto engine = cpu::unicorn();
    for (auto address : {layout, source, table}) engine->map(address, 16384, 6);
    std::array<uint32_t, 2 * Count> pairs{};
    constexpr auto truncated = 16384 - sizeof(pairs) + sizeof(uint32_t);
    auto store = [&](uint64_t address) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(pairs)>>(pairs));
    };
    for (size_t i = 0; i < pairs.size(); i += 2) pairs[i] = uint32_t(0x100 + i);
    store(layout);
    for (size_t i = 1; i < pairs.size(); i += 2) pairs[i] = uint32_t(0x3f800000 + i);
    store(source);
    auto valid = [&](bool copied) { return runtime::valid_viewport<Count>(*engine, layout, source, table, copied); };
    if (valid(false)) throw std::runtime_error("CPU-only viewport table accepted");
    engine->protect_data(table, 16384, 6);
    if (!valid(false) || valid(true) ||
        runtime::valid_viewport<Count>(*engine, layout, source, table + truncated, false) ||
        runtime::valid_viewport<Count>(*engine, layout, source + truncated, table, false) ||
        runtime::valid_viewport<Count>(*engine, layout + truncated, source, table, false))
        throw std::runtime_error("invalid viewport pre-copy checks");
    services::guest_memcpy(engine->memory(), table, source, sizeof(pairs));
    if (!valid(true)) throw std::runtime_error("valid viewport copy rejected");
    for (size_t i = 0; i < pairs.size(); ++i) {
        pairs[i] ^= 0x80000000u;
        store(table);
        if (valid(true)) throw std::runtime_error("changed viewport copy accepted");
        store(source);
        if (valid(false) != bool(i & 1) || valid(true) != bool(i & 1))
            throw std::runtime_error("viewport register validation");
        pairs[i] ^= 0x80000000u;
        store(source);
    }
}

inline void test_agc_viewport() {
    test_viewport_pairs<10>();
    test_viewport_pairs<16>();
}
