#pragma once
#include "runtime/agc_pair.hpp"
#include "services/memory.hpp"

inline void test_agc_pair() {
    using namespace ps5;
    constexpr uint64_t layout = 0x100000, source = 0x110000, table = 0x120000;
    constexpr uint64_t value = layout + 16380;
    auto engine = cpu::unicorn();
    for (auto address : {layout, source, table}) engine->map(address, 16384, 6);
    std::array<uint8_t, 8> pair{1, 2, 3, 4, 5, 6, 7, 0x88};
    engine->write(layout, std::span(pair).first(4));
    engine->write(value, std::span(pair).last(4));
    engine->write(source, pair);
    auto valid = [&](bool byte_value, bool copied) {
        return runtime::valid_context_pair(*engine, layout, byte_value ? value + 3 : value,
                                           byte_value, source, table, copied);
    };
    if (valid(false, false)) throw std::runtime_error("CPU-only context table accepted");
    engine->protect_data(table, 16384, 6);
    if (!valid(false, false) || valid(false, true) ||
        runtime::valid_context_pair(*engine, value + 1, value, false, source, table, false) ||
        runtime::valid_context_pair(*engine, layout, value + 1, false, source, table, false) ||
        runtime::valid_context_pair(*engine, layout, value, false, source + 16380, table, false) ||
        runtime::valid_context_pair(*engine, layout, value, false, source, table + 16380, false))
        throw std::runtime_error("invalid context pair range checks");
    for (bool byte_value : {false, true}) {
        if (byte_value) {
            pair = {1, 2, 3, 4, 0x88, 0, 0, 0};
            engine->write(source, pair);
        }
        if (!valid(byte_value, false) || valid(byte_value, true))
            throw std::runtime_error("invalid context pair before copy");
        services::guest_memcpy(engine->memory(), table, source, pair.size());
        if (!valid(byte_value, true)) throw std::runtime_error("valid context pair rejected");
        for (size_t i = 0; i < pair.size(); ++i) {
            pair[i] ^= 1;
            engine->write(table, pair);
            if (valid(byte_value, true)) throw std::runtime_error("changed context copy accepted");
            engine->write(source, pair);
            if (valid(byte_value, false) || valid(byte_value, true))
                throw std::runtime_error("changed context source accepted");
            pair[i] ^= 1;
            engine->write(source, pair);
            engine->write(table, pair);
        }
    }
}
