#pragma once
#include "runtime/agc_uc_pair.hpp"
#include "services/memory.hpp"

#include <string_view>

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

    // Both update sites can encode topology four. Even then the other
    // wrapper must not publish the copied entry or consume its pending state.
    constexpr uint64_t packet = table + 0x100, other = source + 32;
    store(source, 0x123, 4);
    store(other, 0x123, 4);
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> data{};
        engine->read(address, data);
        return std::bit_cast<uint64_t>(data);
    };
    // The source and copied pair may agree while both disagree with the
    // active line-list selector. Neither phase may publish that value.
    const runtime::indirect::Packet empty{runtime::indirect::uc, uint32_t(table), 0, 0x80000000u, 0};
    engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(empty)>>(empty));
    store(layout, 0x123, 0);
    for (uint32_t mode : {4u, 0x22u, 2u}) {
        engine->write(value, std::bit_cast<std::array<uint8_t, 4>>(mode));
        store(source, 0x123, mode);
        store(table, 0x123, mode);
        for (bool copied : {false, true}) {
            if (runtime::valid_uc_pair(*engine, layout, value, source, table, copied, true) != (mode == 2))
                throw std::runtime_error("wrong line-list configuration accepted");
            runtime::indirect::verify_list(*engine, packet, runtime::indirect::uc, table, 0);
        }
    }
    store(source, 0x123, 4);
    for (auto first : {source, other}) {
        const auto second = first == source ? other : source;
        const runtime::indirect::Packet initial{runtime::indirect::uc, uint32_t(table), 0, 0x80000000u, 0};
        engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(initial)>>(initial));
        runtime::PendingUcPair pending;
        services::guest_memcpy(engine->memory(), table, first, 8);
        pending.copied(first - 0x170, first, word(first));
        auto add = [&](uint64_t site, uint64_t address) {
            return pending.add(*engine, {.rsp = site - 0x170, .rdi = packet, .rsi = 1}, address, word(address));
        };
        auto reject = [&](uint64_t site, uint64_t address, uint64_t count) {
            try {
                add(site, address);
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()) != "invalid_uc_pair_add") throw;
                runtime::indirect::verify_list(*engine, packet, runtime::indirect::uc, table, count);
                return;
            }
            throw std::runtime_error("unmatched UC add accepted");
        };
        reject(second, second, 0);
        reject(second, first, 0);
        reject(first, second, 0);
        store(first, 0x123, 2);
        store(table, 0x123, 2);
        reject(first, first, 0);
        store(first, 0x123, 4);
        store(table, 0x123, 4);
        if (add(first, first)) throw std::runtime_error("matched UC add failed");
        runtime::indirect::verify_list(*engine, packet, runtime::indirect::uc, table, 1);
        reject(first, first, 1);
    }
}
