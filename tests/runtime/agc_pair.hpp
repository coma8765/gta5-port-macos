#pragma once
#include "runtime/agc_pair.hpp"
#include "services/memory.hpp"
#include <map>

inline void test_nested_context() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, dcb = 0x200000;
    constexpr NestedSurface surface{sp - 16, 0x400010, 0x400020, 0x500000, 0x600000};
    constexpr NestedContext site{sp, 0x400030, 0x700000};
    std::map<uint64_t, uint64_t> saved{
        {surface.storage + 0xdf0, site.state},
        {sp + 0x90, dcb}, {sp + 0xa0, site.state}, {sp + 0xd4, 0x25},
        {sp + 0xd8, surface.storage}, {sp + 0xe8, sp + 0x118}, {sp + 0xf0, site.resume},
        {sp + 0x100, surface.target}, {sp + 0x108, surface.storage},
        {sp + 0x118, sp + 0x188}, {sp + 0x120, surface.parent_resume}};
    auto word = [&](uint64_t address) { return saved.at(address); };
    auto valid = [&] { return site.matches(sp, surface, dcb, word); };
    if (!valid()) throw std::runtime_error("nested context owner rejected");
    for (auto& [address, value] : saved) {
        ++value;
        if (valid()) throw std::runtime_error("changed context owner accepted");
        --value;
    }
    if (site.matches(sp + 0x30, surface, dcb, word) ||
        site.matches(sp, surface, dcb + 8, word) || site.matches(sp, {}, dcb, word))
        throw std::runtime_error("crossed context caller");
    for (auto member : {&NestedContext::sp, &NestedContext::resume, &NestedContext::state}) {
        auto changed = site;
        ++(changed.*member);
        if (changed.matches(sp, surface, dcb, word))
            throw std::runtime_error("changed nested context profile");
    }
    // The matching stack copies alone do not establish ownership.
    // Repoint both copies while leaving the selector table unchanged.
    auto shifted = surface;
    shifted.storage += 32;
    saved[sp + 0xd8] = saved[sp + 0x108] = shifted.storage;
    saved[shifted.storage + 0xdf0] = site.state + 16;
    if (site.matches(sp, shifted, dcb, word))
        throw std::runtime_error("nested state does not belong to selector");
    shifted.storage = UINT64_MAX - 0xdef;
    saved[sp + 0xd8] = saved[sp + 0x108] = shifted.storage;
    if (site.matches(sp, shifted, dcb, word))
        throw std::runtime_error("wrapped context storage");
    auto wrapped = site;
    wrapped.sp = UINT64_MAX - 0x100;
    if (wrapped.matches(wrapped.sp, surface, dcb, word))
        throw std::runtime_error("wrapped context frame");
}

inline void test_agc_pair() {
    test_nested_context();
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
