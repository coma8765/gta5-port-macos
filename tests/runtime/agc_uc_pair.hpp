#pragma once
#include "runtime/agc_uc_pair.hpp"
#include "services/memory.hpp"

inline void test_agc_uc_pair() {
    using namespace ps5;
    constexpr uint64_t layout = 0x100000, source = 0x110000, table = 0x120000;
    constexpr uint64_t value = layout + 16380;
    auto engine = cpu::unicorn();
    for (auto address : {layout, source, table}) engine->map(address, 16384, 6);
    auto store = [&](uint64_t address, uint32_t id, uint32_t data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, 8>>(std::array<uint32_t, 2>{id, data}));
    };
    store(layout, 0x123, 0x1200003f);
    engine->write(value, std::bit_cast<std::array<uint8_t, 4>>(uint32_t{0x80000104}));
    store(source, 0x123, 0x92000124);
    auto valid = [&](bool copied) { return runtime::valid_uc_pair(*engine, layout, value, source, table, copied); };
    if (valid(false)) throw std::runtime_error("CPU-only UC table accepted");
    engine->protect_data(table, 16384, 6);
    if (!valid(false) || valid(true) ||
        runtime::valid_uc_pair(*engine, value, value, source, table, false) ||
        runtime::valid_uc_pair(*engine, layout, value + 1, source, table, false) ||
        runtime::valid_uc_pair(*engine, layout, value, source + 16380, table, false) ||
        runtime::valid_uc_pair(*engine, layout, value, source, table + 16380, false))
        throw std::runtime_error("invalid UC pair pre-copy checks");
    services::guest_memcpy(engine->memory(), table, source, 8);
    if (!valid(true)) throw std::runtime_error("valid UC pair rejected");
    store(table, 0x123, 0x92000125);
    if (valid(true)) throw std::runtime_error("changed UC copy accepted");
    store(source, 0x124, 0x92000124);
    if (valid(false)) throw std::runtime_error("changed UC register accepted");
    for (uint32_t wrong : {0x12000024u, 0x9200013fu, 0x80000104u}) {
        store(source, 0x123, wrong);
        store(table, 0x123, wrong);
        if (valid(false) || valid(true)) throw std::runtime_error("wrong UC state accepted");
    }
}
