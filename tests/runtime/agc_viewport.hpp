#pragma once
#include "runtime/agc_viewport.hpp"
#include "services/memory.hpp"
#include <map>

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

inline void test_surface_frame() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, dcb = 0x200000, state = 0x300000;
    constexpr uint64_t old_return = 0x401234;
    const NestedSurface nested{sp, 0x402000, 0x403000, 0x501000, 0x601000};
    std::map<uint64_t, uint64_t> saved{
        {sp + 0xd8, sp + 0xf8}, {sp + 0xe8, dcb}, {sp + 0xf0, nested.target},
        {sp + 0xf8, sp + 0x128}, {sp + 0x100, nested.resume},
        {sp + 0x110, nested.target}, {sp + 0x118, nested.storage},
        {sp + 0x128, sp + 0x198}, {sp + 0x130, nested.parent_resume}};
    auto word = [&](uint64_t address) {
        const auto it = saved.find(address);
        return it == saved.end() ? uint64_t{} : it->second;
    };
    auto valid = [&](uint64_t pass, const NestedSurface& site) {
        return valid_surface_frame(sp, dcb, pass, site, word);
    };
    if (!valid(0, nested)) throw std::runtime_error("nested surface frame rejected");
    if (valid(old_return, nested) || valid(0, {}))
        throw std::runtime_error("unowned nested surface");
    for (auto& [address, value] : saved) {
        ++value;
        if (valid(0, nested)) throw std::runtime_error("changed nested surface frame");
        --value;
    }
    for (auto field : {&NestedSurface::sp, &NestedSurface::resume, &NestedSurface::parent_resume,
                       &NestedSurface::target, &NestedSurface::storage}) {
        auto wrong = nested;
        ++(wrong.*field);
        if (valid(0, wrong)) throw std::runtime_error("changed nested surface profile");
    }
    // Reject a wrapped frame before looking up any guest word.
    auto wrapped = nested;
    wrapped.sp = UINT64_MAX - 0x197;
    if (valid_surface_frame(wrapped.sp, dcb, 0, wrapped, [](uint64_t) -> uint64_t {
            throw std::runtime_error("read from wrapped surface frame");
        })) throw std::runtime_error("accepted wrapped surface frame");
    if (valid_surface_frame(sp, dcb + 8, 0, nested, word))
        throw std::runtime_error("wrong command buffer for nested surface");
    auto missing = nested;
    missing.target = 0;
    saved[sp + 0xf0] = saved[sp + 0x110] = 0;
    if (valid(0, missing)) throw std::runtime_error("missing nested surface target");
    saved[sp + 0xf0] = saved[sp + 0x110] = nested.target;

    // The regular path still requires its active pass and the target
    // pointer stored in the state object, even with a nested site present.
    saved[sp + 0xf8] = sp + 0x168;
    saved[sp + 0x100] = old_return;
    saved[sp + 0x148] = state;
    saved[state + 0x680] = nested.target;
    auto other = nested;
    other.sp += 0x30;
    if (!valid(old_return, other) || valid(0, other) || valid(old_return + 1, other) ||
        valid(old_return, nested)) throw std::runtime_error("mixed surface callers");
    ++saved[state + 0x680];
    if (valid(old_return, other)) throw std::runtime_error("changed surface target");
}

inline void test_agc_viewport() {
    test_surface_frame();
    test_viewport_pairs<10>();
    test_viewport_pairs<16>();
}
